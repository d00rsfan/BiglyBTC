// SPDX-License-Identifier: GPL-2.0-or-later
import com.biglybt.core.Core;
import com.biglybt.core.download.DownloadManager;
import com.biglybt.core.tag.Tag;
import com.biglybt.core.tag.TagFeatureExecOnAssign;
import com.biglybt.core.tag.TagManager;
import com.biglybt.core.tag.TagManagerFactory;
import com.biglybt.core.tag.TagType;
import com.biglybt.core.util.AsyncDispatcher;
import com.biglybt.core.util.BEncoder;
import com.biglybt.core.util.ByteFormatter;
import com.biglybt.pif.download.Download;
import com.biglybt.pif.download.DownloadStub;
import com.biglybt.pifimpl.local.PluginCoreUtils;

import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** Lifecycle oracle for original BiglyBT cb8c6cb9bb97916cbc7e80338a017200ffc3e71f, using EngineOracle/ReferenceFence. */
public final class BiglyBTCArchiveLifecycleOracle {
    private static final byte[] PAYLOAD = "Archived payload\n".getBytes(StandardCharsets.UTF_8);
    private static final byte[] AUXILIARY = {0, 42, -1};
    private static final String EARLY_ACTION_TAG = "\uD801\uDC00";
    private static final String LATE_ACTION_TAG = "\uE000";

    private static void require(boolean condition, String message) {
        if (!condition) {
            throw new IllegalStateException(message);
        }
    }

    private static DownloadManager createVerifiedDownload(Core core, Path root) throws Exception {
        Path payload = Files.createDirectory(root.resolve("payload"));
        Files.write(payload.resolve("archive-payload.bin"), PAYLOAD);
        Map<String, Object> info = new HashMap<>();
        info.put("length", (long) PAYLOAD.length);
        info.put("name", "archive-payload.bin");
        info.put("piece length", 16384L);
        info.put("pieces", MessageDigest.getInstance("SHA-1").digest(PAYLOAD));
        Map<String, Object> torrent = new HashMap<>();
        torrent.put("announce", "http://127.0.0.1:1/announce");
        torrent.put("info", info);
        Path metadata = Files.write(root.resolve("input.torrent"), BEncoder.encode(torrent));
        DownloadManager download = core.getGlobalManager().addDownloadManager(metadata.toString(), null,
                payload.toString(), DownloadManager.STATE_STOPPED, true, false, null);
        require(download != null, "Original rejected the generated torrent");
        download.initialize();
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (download.getState() != DownloadManager.STATE_READY) {
            require(download.getState() != DownloadManager.STATE_ERROR && System.nanoTime() < deadline,
                    "Original disk verification failed: " + download.getErrorDetails());
            Thread.sleep(25);
        }
        require(download.getDiskManager().getPieces()[0].isDone(), "Payload piece was not verified");
        download.stopIt(DownloadManager.STATE_STOPPED, false, false);
        require(download.isDownloadComplete(false), "Stopped download no longer reports verified completion");
        return download;
    }

    private static TagType manualTagType() {
        return TagManagerFactory.getTagManager().getTagType(TagType.TT_DOWNLOAD_MANUAL);
    }

    private static void archive(Core core, Path root, Path profile, List<String> tags) throws Exception {
        DownloadManager download = createVerifiedDownload(core, root);
        for (String name : tags) {
            Tag tag = manualTagType().createTag(name, true);
            tag.addTaggable(download);
            require(tag.hasTaggable(download), "Original tag assignment did not take effect");
        }
        Path stateDir = download.getDownloadState().getStateDir().toPath();
        Files.createDirectories(stateDir.resolve("nested"));
        Files.write(stateDir.resolve("nested/fixture.bin"), AUXILIARY);
        Download pluginDownload = PluginCoreUtils.wrap(download);
        require(pluginDownload.canStubbify(), "Verified original download cannot be archived");
        DownloadStub stub = pluginDownload.stubbify();
        String hash = ByteFormatter.encodeString(stub.getTorrentHash());
        Path archive = profile.resolve("dlarchive");
        require(Files.isRegularFile(archive.resolve(hash + ".dat")), "Missing original archived state");
        require(Arrays.equals(Files.readAllBytes(archive.resolve(hash + "/nested/fixture.bin")), AUXILIARY),
                "Original archive lost the auxiliary tree");
        require(core.getGlobalManager().getDownloadManagers().isEmpty(), "Archive retained an active row");
        require(Arrays.equals(Files.readAllBytes(Paths.get(stub.getSavePath())), PAYLOAD), "Archive changed payload");
        System.out.println("JAVA_ARCHIVED " + hash);
    }

    private static Download restoreWithTagActions(DownloadStub stub, boolean forceLast) throws Exception {
        TagFeatureExecOnAssign early = (TagFeatureExecOnAssign) manualTagType().getTag(EARLY_ACTION_TAG, true);
        TagFeatureExecOnAssign late = (TagFeatureExecOnAssign) manualTagType().getTag(LATE_ACTION_TAG, true);
        early.setActionEnabled(forceLast ? TagFeatureExecOnAssign.ACTION_NOT_FORCE_START
                : TagFeatureExecOnAssign.ACTION_FORCE_START, true);
        late.setActionEnabled(forceLast ? TagFeatureExecOnAssign.ACTION_FORCE_START
                : TagFeatureExecOnAssign.ACTION_NOT_FORCE_START, true);
        Field field = Class.forName("com.biglybt.core.tag.impl.TagDownloadWithState").getDeclaredField("rs_async");
        field.setAccessible(true);
        AsyncDispatcher dispatcher = (AsyncDispatcher) field.get(null);
        CountDownLatch barrier = new CountDownLatch(1);
        TagManager manager = TagManagerFactory.getTagManager();
        manager.setProcessingEnabled(false);
        try {
            Download restored = stub.destubbify();
            dispatcher.dispatch((Runnable) barrier::countDown);
            require(barrier.await(10, TimeUnit.SECONDS), "Original tag action queue did not settle");
            require(restored.isForceStart() == forceLast, "Original force flag differs from saved tag order");
            System.out.println("JAVA_ARCHIVE_TAG_ACTIONS saved_force=" + restored.isForceStart()
                    + " constraints_disabled=true");
            return restored;
        } finally {
            manager.setProcessingEnabled(true);
        }
    }

    private static void restore(Core core, Path profile, String step) throws Exception {
        DownloadStub[] stubs = core.getPluginManager().getDefaultPluginInterface().getDownloadManager().getDownloadStubs();
        require(stubs.length == 1, "Exactly one persisted original stub is required");
        DownloadStub stub = stubs[0];
        String hash = ByteFormatter.encodeString(stub.getTorrentHash());
        Path expected = Paths.get(stub.getSavePath());
        Download restored = step.equals("restore") ? stub.destubbify()
                : restoreWithTagActions(stub, step.equals("restore-force-last"));
        Path restoredPath = Paths.get(restored.getSavePath());
        require(restoredPath.equals(expected) && Arrays.equals(Files.readAllBytes(restoredPath), PAYLOAD),
                "Restore changed the save path or payload");
        require(Arrays.equals(Files.readAllBytes(profile.resolve("active/" + hash + "/nested/fixture.bin")), AUXILIARY),
                "Original restore lost auxiliary files");
        require(!Files.exists(profile.resolve("dlarchive/" + hash + ".dat")), "Restore kept the archived state file");
        require(core.getGlobalManager().getDownloadManagers().size() == 1, "Restore did not add one active row");
        System.out.println("JAVA_RESTORED " + hash);
    }

    private static void observe(Core core, Path root, Path profile, boolean tagged) throws Exception {
        List<DownloadManager> downloads = core.getGlobalManager().getDownloadManagers();
        require(downloads.size() == 1, "Original did not reopen exactly one native-restored torrent");
        DownloadManager restored = downloads.get(0);
        require(restored.getState() == DownloadManager.STATE_STOPPED && restored.isDownloadComplete(false),
                "Original restarted or lost the persisted verified state");
        Path payload = root.resolve("payload/archive-payload.bin");
        require(restored.getSaveLocation().toPath().equals(payload) && Arrays.equals(Files.readAllBytes(payload), PAYLOAD),
                "Native restore changed the original save path or payload");
        String hash = ByteFormatter.encodeString(restored.getTorrent().getHash());
        require(Arrays.equals(Files.readAllBytes(profile.resolve("active/" + hash + "/nested/fixture.bin")), AUXILIARY),
                "Native restore lost original auxiliary files");
        require(core.getPluginManager().getDefaultPluginInterface().getDownloadManager().getDownloadStubs().length == 0,
                "Original still sees a duplicate archived torrent");
        if (tagged) {
            Tag tag = manualTagType().getTag("Kept", true);
            require(tag != null && tag.hasTaggable(restored), "Original did not reopen restored manual tag membership");
            System.out.println("JAVA_REOPENED_ARCHIVE_TAG " + tag.getTagName(true));
        }
        System.out.println("JAVA_REOPENED_NATIVE_RESTORE " + hash);
    }

    public static void main(String[] args) throws Exception {
        require(args.length == 2 && System.getSecurityManager() instanceof ReferenceFence,
                "Usage under ReferenceFence: archive|archive-tagged|archive-actions|restore|restore-force-last|"
                        + "restore-clear-last|observe|observe-tagged PORT");
        Path root = Paths.get(System.getProperty("biglybtc.test.root")).toRealPath();
        Path profile = root.resolve("profile");
        require(profile.equals(Paths.get(System.getProperty("azureus.config.path"))), "Use the isolated profile");
        Core core = EngineOracle.configuredCore(Integer.parseInt(args[1]));
        core.start();
        try {
            if (args[0].equals("archive")) {
                archive(core, root, profile, List.of());
            } else if (args[0].equals("archive-tagged")) {
                archive(core, root, profile, List.of("Kept"));
            } else if (args[0].equals("archive-actions")) {
                archive(core, root, profile, List.of(LATE_ACTION_TAG, "Kept", EARLY_ACTION_TAG));
            } else if (args[0].equals("restore") || args[0].equals("restore-force-last")
                    || args[0].equals("restore-clear-last")) {
                restore(core, profile, args[0]);
            } else if (args[0].equals("observe") || args[0].equals("observe-tagged")) {
                observe(core, root, profile, args[0].equals("observe-tagged"));
            } else {
                throw new IllegalArgumentException("Unknown lifecycle step");
            }
        } finally {
            core.stop();
        }
    }
}
