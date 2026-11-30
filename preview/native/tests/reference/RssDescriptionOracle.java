// SPDX-License-Identifier: GPL-2.0-or-later
package com.biglybt.core.metasearch.impl;

import com.biglybt.core.CoreFactory;
import com.biglybt.core.config.COConfigurationManager;
import com.biglybt.core.metasearch.Result;
import com.biglybt.core.metasearch.SearchParameter;
import com.biglybt.core.metasearch.impl.web.rss.RSSEngine;
import com.biglybt.core.metasearch.impl.web.WebResult;
import com.biglybt.core.subs.impl.SubscriptionHistoryImpl;
import com.biglybt.core.subs.impl.SubscriptionResultImpl;
import com.biglybt.pif.PluginManager;
import com.sun.net.httpserver.HttpServer;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public final class RssDescriptionOracle {
  private static final String FEED = """
      <rss version="2.0" xmlns:vuze="urn:vuze"><channel><title>Controlled feed</title>
      <item><title>First</title><description><![CDATA[<b>7 Seeder(s)</b>, 9&#160;leechers, completed: 23; 1.5 MiB]]></description></item>
      <item><title>Second</title><description>Leechers: 8; Seeders: 4; Complete: 3; 2 KB</description><completed>6</completed><size>2049</size></item>
      <item><title>Third</title><description>1 seederS; Leechers: 123</description><attr name="peers" value="5"/></item>
      <item><title>Fourth</title><description>11 seeders; 16 leechers; completed: 21; 1 MiB</description><seeds>9</seeds><leechers>8</leechers></item>
      <item><title>Fifth</title><description>Preview of the media</description></item>
      <item><title>Sixth</title><description>12&#160;leechers</description></item>
      <item><title>magnet:?xt=urn:btih:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA</title></item>
      <item><title>Release [MAGNET:?xt=urn:btih:BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB&amp;dn=Example]</title></item>
      <item><title>magnet:?xt=urn:btih:BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB</title><enclosure type="application/x-bittorrent" url="/complete.torrent"/></item>
      <item><title>0123456789ABCDEF 0123456789ABCDEF 01234567</title></item>
      <item><title>Tagged (AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA)</title></item>
      <item><title>AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA</title></item>
      <item><title>Metadata</title><category>Music Live</category><tag>Concert &amp;amp; Live</tag>
      <category><![CDATA[<i>Movie releases</i>]]></category><tag>Music Live</tag>
      <comments>1, 234</comments><comments>https://feed.invalid/comments</comments>
      <vuze:superseeds>2</vuze:superseeds><vuze:seeds>17</vuze:seeds><vuze:peers>3</vuze:peers>
      <completed>11</completed><vuze:rank>75</vuze:rank><vuze:rank>2.0</vuze:rank>
      <vuze:contenttype>Games arcade</vuze:contenttype><vuze:playurl>/watch?x=1&amp;y=2</vuze:playurl>
      <vuze:drmkey>license key</vuze:drmkey></item>
      <item><title>No score</title><category>TV Shows</category><vuze:rank>0.25</vuze:rank><vuze:rank/></item>
      <item><title>Inferred score</title><category>Music</category><category>Movie</category></item>
      </channel></rss>
      """;

  private static void require(boolean condition, String message) {
    if (!condition) throw new AssertionError(message);
  }

  private static void checkStructuredResults(Result[] results, int first, int port) throws Exception {
    Result metadata = results[first];
    List<String> tags = List.of("Music Live", "Concert & Live", "Movie releases");
    require(metadata.getCategory().equals("Movie releases") && tags.equals(Arrays.asList(metadata.getTags()))
        && metadata.getContentType().equals("game"), "Original category, tag order or explicit content type differs");
    require(metadata.getNbSuperSeeds() == 2 && metadata.getNbSeeds() == 17 && metadata.getNbPeers() == 3
        && metadata.getComments() == 1234 && metadata.getNbCompleted() == 11, "Original counts differ");
    require(metadata.getRank() == 0.75f && results[first + 1].getRank() == -1.0f
        && results[first + 2].getRank() > 0.06f, "Original explicit, absent or suppressed rank differs");
    require(results[first + 1].getContentType().equals("video") && results[first + 2].getContentType().equals("audio"),
        "Original category inference differs");
    String play = "http://127.0.0.1:" + port + "/watch?x=1&y=2";
    String base = "http://127.0.0.1:" + port + "/";
    require(metadata.getPlayLink().equals(play) && metadata.getDRMKey().equals("license key")
        && metadata.getDownloadLink().equals(base), "Original playback or base fallback differs: "
        + metadata.getPlayLink() + ", " + metadata.getDownloadLink());
    Map<?, ?> json = metadata.toJSONMap();
    int weightedSeeds = Integer.parseInt((String) json.get("s"));
    require(weightedSeeds >= 37 && weightedSeeds <= 46 && json.get("gr").equals("11") && json.get("co").equals("1234")
        && json.get("r").equals("0.75") && json.get("pl").equals(play) && json.get("dk").equals("license key"),
        "Original subscription result fields differ");

    WebResult refreshed = new WebResult(metadata.getEngine(), "", "", null, "");
    refreshed.setNameFromHTML("Metadata");
    refreshed.setCategoryFromHTML("Music Live");
    refreshed.addTagFromHTML("New");
    refreshed.setRankFromHTML("");
    var constructor = SubscriptionResultImpl.class.getDeclaredConstructor(SubscriptionHistoryImpl.class, Result.class);
    constructor.setAccessible(true);
    var prior = constructor.newInstance(null, metadata);
    var next = constructor.newInstance(null, refreshed);
    var update = SubscriptionResultImpl.class.getDeclaredMethod("updateFrom", SubscriptionResultImpl.class, boolean.class);
    update.setAccessible(true);
    require((Boolean) update.invoke(prior, next, false), "Original subscription did not refresh");
    Map<?, ?> refreshedJson = prior.toJSONMap();
    require(refreshedJson.get("tgs").equals(List.of("Music Live", "New", "Concert & Live", "Movie releases"))
        && refreshedJson.get("r").equals("-1.0") && !refreshedJson.containsKey("gr") && !refreshedJson.containsKey("co")
        && !refreshedJson.containsKey("pl") && !refreshedJson.containsKey("dk"), "Original update merge differs");
    System.out.println("JAVA_RSS_METADATA tags=" + tags + " weightedSeeds=" + weightedSeeds
        + " comments=1234 completed=11 rank=0.75 refreshed=" + refreshedJson.get("tgs"));
  }

  @SuppressWarnings("removal")
  public static void main(String[] args) throws Exception {
    var server = HttpServer.create(new InetSocketAddress("127.0.0.1", 0), 1);
    server.createContext("/feed", exchange -> {
      byte[] bytes = FEED.getBytes(StandardCharsets.UTF_8);
      exchange.getResponseHeaders().set("Content-Type", "application/rss+xml; charset=utf-8");
      exchange.sendResponseHeaders(200, bytes.length);
      try (var output = exchange.getResponseBody()) { output.write(bytes); }
    });
    server.start();
    try {
      System.setProperty("biglybtc.test.ports", Integer.toString(server.getAddress().getPort()));
      System.setSecurityManager((SecurityManager) Class.forName("ReferenceFence").getConstructor().newInstance());
      Class.forName("com.biglybt.core.util.Debug");
      COConfigurationManager.setParameter("TCP.Listen.Port.Enable", false);
      COConfigurationManager.setParameter("UDP.Listen.Port.Enable", false);
      COConfigurationManager.setParameter("UDP.NonData.Listen.Port.Enable", false);
      COConfigurationManager.setParameter("VersionCheck.CheckAtStart", false);
      var plugins = PluginManager.getDefaults();
      for (String plugin : plugins.getDefaultPlugins()) plugins.setDefaultPluginEnabled(plugin, false);
      CoreFactory.create();
      var metasearch = new MetaSearchImpl(null) {
        @Override protected void log(String line) {}
        @Override protected void log(String line, Throwable failure) {}
      };
      var engine = new RSSEngine(metasearch, 41, 0, 1, "RSS description fixture",
          "http://127.0.0.1:" + server.getAddress().getPort() + "/feed", false, "transparent", null, new String[0]);
      Result[] results = engine.search(new SearchParameter[0], new HashMap<>(), 32, 32, null, null);
      long[][] expected = {{7, -1, 23, 1572864}, {4, 8, 6, 2049}, {1, 5, -1, -1},
          {9, 8, -1, -1}, {-1, -1, -1, -1}, {-1, 12, -1, -1}};
      if (results.length != expected.length + 9) throw new AssertionError("Unexpected result count " + results.length);
      for (int index = 0; index < expected.length; ++index) {
        Result item = results[index];
        long[] values = {item.getNbSeeds(), item.getNbPeers(), item.getNbCompleted(), item.getSize()};
        if (!Arrays.equals(values, expected[index])) {
          throw new AssertionError(item.getName() + " " + Arrays.toString(values));
        }
        System.out.println(item.getName() + " " + Arrays.toString(values));
      }
      String[] expectedLinks = { "magnet:?xt=urn:btih:" + "A".repeat(32),
          "MAGNET:?xt=urn:btih:" + "B".repeat(32) + "&dn=Example",
          "http://127.0.0.1:" + server.getAddress().getPort() + "/complete.torrent",
          "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567", "magnet:?xt=urn:btih:" + "0".repeat(40),
          "magnet:?xt=urn:btmh:1220" + "0".repeat(64) };
      for (int index = 0; index < expectedLinks.length; ++index) {
        String link = results[expected.length + index].getDownloadLink();
        if (!expectedLinks[index].equals(link)) throw new AssertionError("Unexpected fallback link " + link);
        System.out.println(link);
      }
      checkStructuredResults(results, expected.length + expectedLinks.length, server.getAddress().getPort());
    } finally {
      server.stop(0);
    }
  }
}
