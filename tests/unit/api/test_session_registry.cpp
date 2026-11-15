#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "api/StreamApiServer.h"
#include "httplib.h"
#include "observe/MetricsRegistry.h"
#include "support/free_port.h"

using streamsight::api::StreamApiServer;
using streamsight::ffmpeg::StreamSessionConfig;

TEST(StreamApiServer, CreatesAndListsSessions) {
  StreamApiServer server(19999);
  StreamSessionConfig cfg;
  cfg.input_url = "test.mp4";
  cfg.enable_ai = false;
  cfg.enable_audio = false;

  const std::string id1 = server.CreateSession(cfg);
  EXPECT_FALSE(id1.empty());
  EXPECT_EQ(server.ListSessions().size(), 1u);

  const std::string id2 = server.CreateSession(cfg);
  EXPECT_FALSE(id2.empty());
  EXPECT_NE(id1, id2);
  EXPECT_EQ(server.ListSessions().size(), 2u);
}

TEST(StreamApiServer, RemovesSessions) {
  StreamApiServer server(19998);
  StreamSessionConfig cfg;
  cfg.enable_ai = false;
  cfg.enable_audio = false;

  const std::string id = server.CreateSession(cfg);
  EXPECT_EQ(server.ListSessions().size(), 1u);
  EXPECT_TRUE(server.RemoveSession(id));
  EXPECT_EQ(server.ListSessions().size(), 0u);
  EXPECT_FALSE(server.RemoveSession("nonexistent"));
}

TEST(StreamApiServer, GetsSessionStatus) {
  StreamApiServer server(19997);
  StreamSessionConfig cfg;
  cfg.enable_ai = false;
  cfg.enable_audio = false;

  const std::string id = server.CreateSession(cfg);
  const auto status = server.GetSessionStatus(id);
  EXPECT_EQ(status.stream_id, id);
  EXPECT_FALSE(status.running);
}

TEST(StreamApiServer, RegistersExternalSession) {
  StreamApiServer server(19993);
  StreamSessionConfig cfg;
  cfg.input_url = "external.mp4";
  cfg.enable_ai = false;
  cfg.enable_audio = false;

  auto session = std::make_shared<streamsight::ffmpeg::StreamSession>(cfg);
  const std::string id = server.RegisterSession(session);

  EXPECT_FALSE(id.empty());
  EXPECT_EQ(server.ListSessions().size(), 1u);
  EXPECT_EQ(server.GetSession(id), session);
}

// Characterization test: UpdateResult/AddEvent expose no public getter, so
// this only pins down that accepting a result and an event does not crash.
TEST(StreamApiServer, AcceptingResultsAndEventsDoesNotCrash) {
  StreamApiServer server(19996);
  streamsight::ai::AnalysisResult result;
  result.frame_id = 42;
  result.timestamp_ms = 1000;

  server.UpdateResult(result);
  server.AddEvent(result);
}

TEST(StreamApiServer, AcceptsNullDatabaseAndRecognizer) {
  StreamApiServer server(19995, nullptr, nullptr);
  EXPECT_FALSE(server.IsRunning());
}

TEST(StreamApiServer, MissingSessionReturnsNull) {
  StreamApiServer server(19994);
  EXPECT_EQ(server.GetSession("nonexistent"), nullptr);
}

TEST(MediaSessionStats, AggregatesGaugesPerSessionAndClient) {
  std::map<std::string, double> snapshot = {
      {"session.1.client.127.0.0.1_50000.output_kbps", 2100},
      {"session.1.client.127.0.0.1_50000.fps", 25},
      {"session.1.client.127.0.0.1_50000.watermark", 3.5},
      {"session.1.client.127.0.0.1_50001.output_kbps", 1900},
      {"session.1.client.127.0.0.1_50001.backpressure_drops", 4},
      {"session.2.client.10.0.0.7_6000.output_kbps", 800},
      // Unrelated scopes must be ignored.
      {"admission.rejections", 3},
      {"latency.rtsp.rtp_send.count", 10},
  };

  const std::string json = StreamApiServer::MediaSessionStatsJson(snapshot);

  // Session 1 aggregates both clients; session 2 is separate.
  EXPECT_NE(json.find("\"session_id\":1"), std::string::npos);
  EXPECT_NE(json.find("\"session_id\":2"), std::string::npos);
  EXPECT_NE(json.find("\"output_kbps\":4000"), std::string::npos);
  EXPECT_NE(json.find("\"output_kbps\":800"), std::string::npos);
  // Per-client IPv4 + port token is reassembled, not split.
  EXPECT_NE(json.find("\"client\":\"127.0.0.1_50000\""), std::string::npos);
  EXPECT_NE(json.find("\"client\":\"10.0.0.7_6000\""), std::string::npos);
  EXPECT_NE(json.find("\"backpressure_drops\":4"), std::string::npos);
  // Non-session keys never appear.
  EXPECT_EQ(json.find("admission"), std::string::npos);
}

TEST(MediaSessionStats, FiltersBySessionId) {
  std::map<std::string, double> snapshot = {
      {"session.1.client.127.0.0.1_50000.output_kbps", 2100},
      {"session.2.client.127.0.0.1_50001.output_kbps", 800},
  };

  const std::string only1 =
      StreamApiServer::MediaSessionStatsJson(snapshot, "1");
  EXPECT_NE(only1.find("\"session_id\":1"), std::string::npos);
  EXPECT_EQ(only1.find("\"session_id\":2"), std::string::npos);

  const std::string unknown =
      StreamApiServer::MediaSessionStatsJson(snapshot, "99");
  EXPECT_EQ(unknown.find("\"session_id\":"), std::string::npos);
}

TEST(MediaSessionStats, EmptySnapshotYieldsEmptyList) {
  const std::string json = StreamApiServer::MediaSessionStatsJson({});
  EXPECT_NE(json.find("\"sessions\":[]"), std::string::npos);
}

TEST(MediaSessionStats, HttpEndpointServesStatsAnd404sUnknownIds) {
  const uint16_t port = streamsight::test::FreeTcpPort();
  ASSERT_NE(port, 0);

  StreamApiServer server(port);
  ASSERT_TRUE(server.Start());

  // Seed one client's gauges through the shared registry.
  auto& metrics = streamsight::observe::MetricsRegistry::Instance();
  metrics.SetGauge("session", "7.client.127.0.0.1_40000.output_kbps", 1234);
  metrics.SetGauge("session", "7.client.127.0.0.1_40000.fps", 30);

  httplib::Client client("127.0.0.1", port);
  client.set_connection_timeout(2, 0);

  // Start() spawns the serving thread; the listener may not be accepting
  // yet, so poll until the first request lands.
  std::unique_ptr<httplib::Result> list;
  for (int attempt = 0; attempt < 100; ++attempt) {
    list = std::make_unique<httplib::Result>(
        client.Get("/api/v1/rtsp/sessions"));
    if (*list) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(*list);
  EXPECT_EQ((*list)->status, 200);
  EXPECT_NE((*list)->body.find("\"session_id\":7"), std::string::npos);
  EXPECT_NE((*list)->body.find("\"client\":\"127.0.0.1_40000\""),
            std::string::npos);

  const auto detail = client.Get("/api/v1/rtsp/sessions/7");
  ASSERT_TRUE(detail);
  EXPECT_EQ(detail->status, 200);
  EXPECT_NE(detail->body.find("\"fps\":30"), std::string::npos);

  const auto missing = client.Get("/api/v1/rtsp/sessions/12345");
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status, 404);

  // Leave the registry clean for other tests in this process.
  metrics.RemovePrefix("session.7.");

  server.Stop();
}
