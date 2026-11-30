// SPDX-License-Identifier: GPL-2.0-or-later
import com.biglybt.core.Core;
import com.biglybt.core.download.DownloadManager;
import com.biglybt.core.tag.Tag;
import com.biglybt.core.tag.TagFeatureExecOnAssign;
import com.biglybt.core.tag.TagManager;
import com.biglybt.core.tag.TagManagerFactory;
import com.biglybt.core.tag.TagType;
import com.biglybt.core.util.AsyncDispatcher;
import com.biglybt.core.util.BDecoder;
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
import java.util.ArrayList;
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

    private static AsyncDispatcher assignmentDispatcher() throws ReflectiveOperationException {
        Field field = Class.forName("com.biglybt.core.tag.impl.TagDownloadWithState").getDeclaredField("rs_async");
        field.setAccessible(true);
        return (AsyncDispatcher) field.get(null);
    }

    private static Download restoreWithTagActions(DownloadStub stub, boolean forceLast) throws Exception {
        TagFeatureExecOnAssign early = (TagFeatureExecOnAssign) manualTagType().getTag(EARLY_ACTION_TAG, true);
        TagFeatureExecOnAssign late = (TagFeatureExecOnAssign) manualTagType().getTag(LATE_ACTION_TAG, true);
        early.setActionEnabled(forceLast ? TagFeatureExecOnAssign.ACTION_NOT_FORCE_START
                : TagFeatureExecOnAssign.ACTION_FORCE_START, true);
        late.setActionEnabled(forceLast ? TagFeatureExecOnAssign.ACTION_FORCE_START
                : TagFeatureExecOnAssign.ACTION_NOT_FORCE_START, true);
        AsyncDispatcher dispatcher = assignmentDispatcher();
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

    private static Download restoreWithMembershipActions(DownloadStub stub, String phase) throws Exception {
        TagType type = manualTagType();
        Tag source = type.getTag("On restore", true);
        Tag second = type.getTag("Second", true);
        Tag victim = type.getTag("Victim", true);
        Tag stage = type.createTag("Stage", true);
        Tag transientTag = type.createTag("Transient", true);
        Tag finalTag = type.createTag("Final", true);
        Tag disabledTarget = type.createTag("Disabled target", true);
        ((TagFeatureExecOnAssign) source).setTagAssigns(List.of(stage, transientTag));
        ((TagFeatureExecOnAssign) source).setTagRemoves(List.of(transientTag, victim));
        ((TagFeatureExecOnAssign) second).setTagAssigns(List.of(victim));
        List<Tag> assignedByStage = new ArrayList<>(List.of(source, transientTag, finalTag));
        List<Tag> expectedMembers = new ArrayList<>(List.of(source, second, stage, transientTag, finalTag));
        boolean mixed = phase.startsWith("restore-mixed-");
        if (mixed) {
            ((TagFeatureExecOnAssign) source).setActionEnabled(TagFeatureExecOnAssign.ACTION_FORCE_START, true);
            Tag lifecycle = type.createTag("Lifecycle", true);
            TagFeatureExecOnAssign effect = (TagFeatureExecOnAssign) lifecycle;
            int action = switch (phase) {
                case "restore-mixed-pause", "restore-mixed-resume" -> TagFeatureExecOnAssign.ACTION_PAUSE;
                case "restore-mixed-stop" -> TagFeatureExecOnAssign.ACTION_STOP;
                case "restore-mixed-queue" -> TagFeatureExecOnAssign.ACTION_QUEUE;
                default -> throw new IllegalArgumentException(phase);
            };
            effect.setActionEnabled(action, true);
            if (phase.equals("restore-mixed-resume")) {
                Tag resume = type.createTag("Resume", true);
                ((TagFeatureExecOnAssign) resume).setActionEnabled(TagFeatureExecOnAssign.ACTION_RESUME, true);
                effect.setTagAssigns(List.of(resume));
                expectedMembers.add(resume);
            }
            assignedByStage.add(lifecycle);
            expectedMembers.add(lifecycle);
        }
        ((TagFeatureExecOnAssign) stage).setTagAssigns(assignedByStage);
        ((TagFeatureExecOnAssign) stage).setTagRemoves(List.of(victim));
        TagFeatureExecOnAssign disabled = (TagFeatureExecOnAssign) finalTag;
        disabled.setTagAssigns(List.of(disabledTarget));
        disabled.setActionEnabled(TagFeatureExecOnAssign.ACTION_ASSIGN_TAGS, false);

        AsyncDispatcher dispatcher = assignmentDispatcher();
        CountDownLatch hold = new CountDownLatch(1);
        TagManager manager = TagManagerFactory.getTagManager();
        manager.setProcessingEnabled(false);
        dispatcher.dispatch((Runnable) () -> {
            try {
                hold.await(10, TimeUnit.SECONDS);
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
            }
        });
        try {
            Download restored = stub.destubbify();
            hold.countDown();
            // Each new barrier also waits for the next layer of cascaded actions.
            for (int pass = 0; pass < (mixed ? 5 : 2); pass++) {
                CountDownLatch barrier = new CountDownLatch(1);
                dispatcher.dispatch((Runnable) barrier::countDown);
                require(barrier.await(10, TimeUnit.SECONDS), "Original membership actions did not settle");
            }
            DownloadManager download = PluginCoreUtils.unwrap(restored);
            for (Tag tag : expectedMembers) {
                require(tag.hasTaggable(download), "Expected original membership in " + tag.getTagName(true));
            }
            for (Tag tag : List.of(victim, disabledTarget)) {
                require(!tag.hasTaggable(download), "Unexpected original membership in " + tag.getTagName(true));
            }
            if (mixed) {
                boolean expectPause = phase.equals("restore-mixed-pause");
                boolean expectForce = phase.equals("restore-mixed-resume");
                require(download.isPaused() == expectPause && restored.isForceStart() == expectForce,
                        "Original pause or force result differs from dispatch order");
                if (!expectForce) {
                    int expectedState = phase.equals("restore-mixed-queue")
                            ? DownloadManager.STATE_QUEUED : DownloadManager.STATE_STOPPED;
                    require(download.getState() == expectedState, "Unexpected original final lifecycle state " + download.getState());
                }
                System.out.println("JAVA_ARCHIVE_MIXED step=" + phase + " paused=" + download.isPaused()
                        + " forced=" + restored.isForceStart() + " state=" + download.getState());
            } else {
                System.out.println("JAVA_ARCHIVE_MEMBERSHIP_ACTIONS assigned=Stage,Transient,Final removed=Victim disabled=Disabled_target");
            }
            return restored;
        } finally {
            hold.countDown();
            manager.setProcessingEnabled(true);
        }
    }

    private static void restore(Core core, Path profile, String step) throws Exception {
        DownloadStub[] stubs = core.getPluginManager().getDefaultPluginInterface().getDownloadManager().getDownloadStubs();
        require(stubs.length == 1, "Exactly one persisted original stub is required");
        DownloadStub stub = stubs[0];
        String hash = ByteFormatter.encodeString(stub.getTorrentHash());
        Path expected = Paths.get(stub.getSavePath());
        Download restored;
        if (step.equals("restore-membership-actions") || step.startsWith("restore-mixed-")) {
            restored = restoreWithMembershipActions(stub, step);
        } else {
            restored = step.equals("restore") ? stub.destubbify()
                    : restoreWithTagActions(stub, step.equals("restore-force-last"));
        }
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
                        + "restore-clear-last|archive-membership-actions|restore-membership-actions|restore-mixed-{pause,resume,stop,queue}|"
                        + "observe|observe-tagged PORT");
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
            } else if (args[0].equals("archive-membership-actions")) {
                archive(core, root, profile, List.of("Victim", "Second", "On restore"));
            } else if (args[0].equals("restore") || args[0].equals("restore-force-last")
                    || args[0].equals("restore-clear-last") || args[0].equals("restore-membership-actions")
                    || args[0].startsWith("restore-mixed-")) {
                restore(core, profile, args[0]);
            } else if (args[0].equals("observe") || args[0].equals("observe-tagged")) {
                observe(core, root, profile, args[0].equals("observe-tagged"));
            } else {
                throw new IllegalArgumentException("Unknown lifecycle step");
            }
        } finally {
            core.stop();
        }
        if (args[0].equals("restore-mixed-pause")) {
            Map<String, Object> inventory = BDecoder.decode(Files.readAllBytes(profile.resolve("downloads.config")));
            List<?> paused = (List<?>) inventory.get("pause_data");
            require(paused != null && paused.size() == 1 && paused.get(0) instanceof Map, "Original did not save one pause");
            Map<?, ?> pause = (Map<?, ?>) paused.get(0);
            require(Long.valueOf(1).equals(pause.get("force")) && Long.valueOf(1).equals(pause.get("owner")),
                    "Original did not retain forced resume and the general pause owner");
            System.out.println("JAVA_ARCHIVE_MIXED_PERSISTED pause_owner=1 force_on_resume=1");
        }
    }
}
