#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "net/EventLoop.h"
#include "observe/MetricsRegistry.h"
#include "rtsp/RtspEvents.h"
#include "rtsp/RtspServer.h"

using streamsight::observe::MetricsRegistry;
using streamsight::rtsp::AdmissionRejectedEvent;
using streamsight::rtsp::RtspServer;

TEST(RtspAdmissionEvent, PublishesEventAndIncrementsCounter) {
  streamsight::net::EventLoop loop(1);
  // TaskScheduler::Start() resets its shutdown flag when the thread begins,
  // so destroying the loop immediately after construction can race with the
  // start and block in Quit() forever. Round-trip one trigger event first so
  // the thread is definitely past startup before teardown.
  std::atomic<bool> scheduler_running{false};
  ASSERT_TRUE(loop.AddTriggerEvent(
      [&scheduler_running]() { scheduler_running = true; }));
  while (!scheduler_running.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  auto server = RtspServer::Create(&loop);

  MetricsRegistry& metrics = MetricsRegistry::Instance();
  const double before = metrics.GetMetric("admission", "rejections");

  std::vector<AdmissionRejectedEvent> received;
  auto handle = server->GetAdmissionEventBus().Subscribe(
      [&received](const AdmissionRejectedEvent& event) {
        received.push_back(event);
      });

  AdmissionRejectedEvent event;
  event.session_id = 7;
  event.client = "127.0.0.1_4567";
  event.reason = "bandwidth";
  event.current_clients = 3;
  event.max_clients = 4;
  event.total_kbps = 5000;
  event.max_total_kbps = 5000;
  server->RecordAdmissionRejection(event);

  ASSERT_EQ(received.size(), 1u);
  EXPECT_EQ(received[0].session_id, 7u);
  EXPECT_EQ(received[0].client, "127.0.0.1_4567");
  EXPECT_EQ(received[0].reason, "bandwidth");
  EXPECT_EQ(received[0].current_clients, 3u);
  EXPECT_EQ(received[0].max_clients, 4u);
  EXPECT_EQ(received[0].total_kbps, 5000u);
  EXPECT_EQ(received[0].max_total_kbps, 5000u);

  EXPECT_DOUBLE_EQ(metrics.GetMetric("admission", "rejections"), before + 1.0);

  server->GetAdmissionEventBus().Unsubscribe(handle);
}
