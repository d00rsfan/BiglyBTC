// SPDX-License-Identifier: GPL-2.0-or-later
import com.biglybt.core.Core;
import com.biglybt.core.config.COConfigurationManager;
import com.biglybt.pif.tracker.Tracker;
import com.biglybt.pif.tracker.web.TrackerWebPageGenerator;

import java.net.ConnectException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Base64;
import java.util.concurrent.atomic.AtomicInteger;

/** Loopback reference for the embedded tracker web dispatcher in BiglyBT cb8c6cb9bb97916cbc7e80338a017200ffc3e71f. */
public final class BiglyBTCTrackerWebOracle {
    private static final String TARGET = "/catalog?q=a%2Bb";
    private static final String REDIRECT = "https://example.invalid/tracker";
    private static final String JSON = "{\"owned\":true}";
    private static final String PASSWORD = "only-web:password";

    private static void require(boolean condition, String message) {
        if (!condition) {
            throw new IllegalStateException(message);
        }
    }

    private static String request(int port, String method, String target, boolean authenticated) throws Exception {
        String credentials = Base64.getEncoder().encodeToString(("Keeper:" + PASSWORD).getBytes(StandardCharsets.UTF_8));
        String header = method + " " + target + " HTTP/1.1\r\nHost: 127.0.0.1:" + port + "\r\n"
                + "X-Fixture: original\r\nConnection: close\r\n"
                + (authenticated ? "Authorization: Basic " + credentials + "\r\n" : "") + "\r\n";
        long until = System.nanoTime() + 10_000_000_000L;
        while (true) {
            try (Socket socket = new Socket()) {
                socket.connect(new InetSocketAddress("127.0.0.1", port), 1000);
                socket.setSoTimeout(5000);
                socket.getOutputStream().write(header.getBytes(StandardCharsets.US_ASCII));
                return new String(socket.getInputStream().readAllBytes(), StandardCharsets.ISO_8859_1);
            } catch (ConnectException notReady) {
                require(System.nanoTime() < until, "Original tracker did not bind the owned loopback endpoint");
                Thread.sleep(50);
            }
        }
    }

    public static void main(String[] args) throws Exception {
        require(args.length == 2 && System.getSecurityManager() instanceof ReferenceFence,
                "Usage under ReferenceFence: ENGINE_PORT TRACKER_PORT");
        Core core = EngineOracle.configuredCore(Integer.parseInt(args[0]));
        int port = Integer.parseInt(args[1]);
        COConfigurationManager.setParameter("Tracker IP", "127.0.0.1");
        COConfigurationManager.setParameter("Bind IP for Tracker", "127.0.0.1");
        COConfigurationManager.setParameter("Tracker Port Enable", true);
        COConfigurationManager.setParameter("Tracker Port", port);
        COConfigurationManager.setParameter("Tracker Port SSL Enable", false);
        COConfigurationManager.setParameter("Tracker Port UDP Enable", false);
        COConfigurationManager.setParameter("Tracker NAT Check Enable", false);
        COConfigurationManager.setParameter("Tracker Server Not Found Redirect", "  " + REDIRECT + "  ");
        COConfigurationManager.setParameter("Tracker Password Enable Web", true);
        COConfigurationManager.setParameter("Tracker Password Web HTTPS Only", false);
        COConfigurationManager.setParameter("Tracker Password Enable Torrent", false);
        COConfigurationManager.setParameter("Tracker Username", "keeper");
        COConfigurationManager.setParameter("Tracker Password", MessageDigest.getInstance("SHA-1")
                .digest(PASSWORD.getBytes(StandardCharsets.UTF_8)));
        core.start();
        try {
            Tracker tracker = core.getPluginManager().getDefaultPluginInterface().getTracker();
            AtomicInteger first = new AtomicInteger();
            AtomicInteger second = new AtomicInteger();
            AtomicInteger third = new AtomicInteger();
            tracker.addPageGenerator((request, response) -> {
                first.incrementAndGet();
                return false;
            });
            TrackerWebPageGenerator page = (request, response) -> {
                second.incrementAndGet();
                if (!request.getURL().equals(TARGET)) { return false; }
                require(request.getUser().equals("Keeper") && request.getClientAddress().equals("127.0.0.1")
                        && request.getLocalAddress().getPort() == port && request.getClientAddress2().getPort() != 0
                        && request.getHeaders().get("x-fixture").equals("original"), "Original generator request fields differ");
                response.setContentType("application/json");
                response.setHeader("Cache-Control", "no-store");
                response.getOutputStream().write(JSON.getBytes(StandardCharsets.US_ASCII));
                return true;
            };
            tracker.addPageGenerator(page);
            tracker.addPageGenerator((request, response) -> {
                third.incrementAndGet();
                return false;
            });

            require(request(port, "GET", TARGET, false).startsWith("HTTP/1.1 401"), "Original challenged neither credentials nor provider");
            require(first.get() == 0 && second.get() == 0 && third.get() == 0, "Original dispatched before authentication");
            String body = request(port, "GET", TARGET, true);
            require(body.startsWith("HTTP/1.1 200") && body.endsWith("\r\n\r\n" + JSON)
                    && body.contains("Cache-Control: no-store"), "Original generator did not handle GET");
            String head = request(port, "HEAD", TARGET, true);
            require(head.startsWith("HTTP/1.1 200") && head.contains("Content-Length: " + JSON.length())
                    && head.endsWith("\r\n\r\n"), "Original HEAD did not preserve framing");
            require(first.get() == 2 && second.get() == 2 && third.get() == 0, "Original dispatch order differs");
            tracker.removePageGenerator(page);
            String redirect = request(port, "GET", TARGET, true);
            require(redirect.startsWith("HTTP/1.1 301") && redirect.contains("Location: " + REDIRECT + "\r\n"),
                    "Original did not use its saved redirect after dispatch declined");
            require(first.get() == 3 && second.get() == 2 && third.get() == 1, "Original still invoked the removed provider");
            System.out.println("JAVA_TRACKER_WEB authenticates_before_dispatch=true ordered=true HEAD=true redirect_after_removal=301");
        } finally {
            core.stop();
        }
    }
}
