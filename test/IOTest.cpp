// Copyright (c) 2026 Tap Turtle
// See LICENSE for license details.

#include <gtest/gtest.h>

#include <CoreAudio/HostTime.h>
#include <cmath>
#include <algorithm>
#include <numeric>
#include <vector>

#include "TestSupport.hpp"

namespace ProxyAudio::Test {
namespace {

TEST(ProxyIOTest, RejectsMissingZeroChannelAndNonFloatOutputStreams) {
  {
    ProxyAudioScenario scenario;
    DeviceSpec spec;
    spec.hasOutputStream = false;
    spec.hasVolume = false;
    spec.hasMute = false;
    scenario.AddDevice("no-output", spec);
    auto proxy = scenario.CreateProxy("no-output");
    ASSERT_NE(proxy, nullptr);
    EXPECT_EQ(proxy->OnStartIO(), kAudioHardwareNotRunningError);
    EXPECT_EQ(scenario.hardware.CallCount(
                  FakeAudioHardware::Operation::CreateIOProc),
              0u);
  }

  {
    ProxyAudioScenario scenario;
    DeviceSpec spec;
    spec.channels = 0;
    scenario.AddDevice("zero-channel", spec);
    auto proxy = scenario.CreateProxy("zero-channel");
    ASSERT_NE(proxy, nullptr);
    EXPECT_EQ(proxy->OnStartIO(), kAudioHardwareNotRunningError);
  }

  {
    ProxyAudioScenario scenario;
    scenario.AddDevice("integer");
    auto format = Float32Format();
    format.mFormatFlags = kAudioFormatFlagIsSignedInteger |
                          kAudioFormatFlagIsPacked;
    scenario.hardware.Set(scenario.StreamID("integer"),
                          Address(kAudioStreamPropertyVirtualFormat), format);
    auto proxy = scenario.CreateProxy("integer");
    ASSERT_NE(proxy, nullptr);
    EXPECT_EQ(proxy->OnStartIO(), kAudioHardwareNotRunningError);
  }
}

TEST(ProxyIOTest, HandlesCreateAndAsynchronousStartFailures) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);

  scenario.hardware.FailNext(FakeAudioHardware::Operation::CreateIOProc,
                             kAudioHardwareUnspecifiedError,
                             scenario.DeviceID("speaker"));
  ASSERT_EQ(proxy->OnStartIO(), noErr);
  scenario.dispatch.DrainAll();
  proxy->OnStopIO();
  EXPECT_FALSE(ProxyDeviceTestAccess::IsRunning(*proxy));
  EXPECT_EQ(ProxyDeviceTestAccess::RingCapacity(*proxy), 0u);

  scenario.hardware.QueueStartResult(kAudioHardwareNotRunningError);
  ASSERT_EQ(proxy->OnStartIO(), noErr);
  EXPECT_TRUE(ProxyDeviceTestAccess::IsRunning(*proxy));
  ASSERT_EQ(scenario.dispatch.Pending(), 1u);
  scenario.dispatch.DrainOne();
  EXPECT_FALSE(ProxyDeviceTestAccess::IsRunning(*proxy));
  proxy->OnStopIO();

  EXPECT_EQ(scenario.hardware.CallCount(
                FakeAudioHardware::Operation::CreateIOProc),
            2u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StartIOProc),
      1u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StopIOProc),
      1u);
  EXPECT_EQ(scenario.hardware.CallCount(
                FakeAudioHardware::Operation::DestroyIOProc),
            1u);
}

TEST(ProxyIOTest, StopBeforeRegistrationCannotStartStaleSession) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);

  scenario.hardware.QueueStartResult(noErr);
  ASSERT_EQ(proxy->OnStartIO(), noErr);
  const auto firstGeneration = ProxyDeviceTestAccess::Generation(*proxy);
  proxy->OnStopIO();
  ASSERT_EQ(proxy->OnStartIO(), noErr);
  EXPECT_GT(ProxyDeviceTestAccess::Generation(*proxy), firstGeneration);
  EXPECT_TRUE(ProxyDeviceTestAccess::IsRunning(*proxy));

  scenario.dispatch.DrainOne();
  EXPECT_TRUE(ProxyDeviceTestAccess::IsRunning(*proxy))
      << "a stale registration changed the new session";
  scenario.dispatch.DrainOne();
  EXPECT_TRUE(ProxyDeviceTestAccess::IsRunning(*proxy));
  proxy->OnStopIO();
  scenario.dispatch.DrainAll();

  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::CreateIOProc),
      2u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StartIOProc),
      1u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StopIOProc),
      1u);
  EXPECT_EQ(scenario.hardware.CallCount(
                FakeAudioHardware::Operation::DestroyIOProc),
            2u);
}

TEST(ProxyIOTest, PreservesSamplesAcrossBuffersAndZeroFillsUnderruns) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);
  scenario.Start("speaker");
  // Writes can precede target registration. A partial reserve must stay
  // queued until a full reserve is available.
  const std::vector<Float32> first(1024, 0.125f);
  scenario.Write("speaker", first);
  scenario.dispatch.DrainAll();
  const auto waiting = scenario.ReadTarget("speaker", {1024}, 1.0f);
  EXPECT_EQ(waiting.buffers[0], std::vector<Float32>(1024, 0.0f));
  EXPECT_EQ(ProxyDeviceTestAccess::RingCount(*proxy), first.size());
  const std::vector<Float32> second(1024, -0.25f);
  scenario.Write("speaker", second);
  EXPECT_EQ(scenario.ReadTarget("speaker", {1024}).buffers[0], first);
  EXPECT_EQ(scenario.ReadTarget("speaker", {1024}).buffers[0], second);

  const std::vector<Float32> samples{0.1f, 0.2f, 0.3f, 0.4f,
                                     0.5f, 0.6f, 0.7f, 0.8f};
  scenario.Write("speaker", samples);
  auto output = scenario.ReadTarget("speaker", {3, 5});
  ASSERT_EQ(output.status, noErr);
  EXPECT_EQ(output.buffers[0],
            (std::vector<Float32>{0.1f, 0.2f, 0.3f}));
  EXPECT_EQ(output.buffers[1],
            (std::vector<Float32>{0.4f, 0.5f, 0.6f, 0.7f, 0.8f}));
  EXPECT_EQ(ProxyDeviceTestAccess::Underruns(*proxy), 0u);

  scenario.Write("speaker", {0.25f, -0.25f});
  output = scenario.ReadTarget("speaker", {6}, 1.0f);
  EXPECT_EQ(output.buffers[0],
            (std::vector<Float32>{0.25f, -0.25f, 0.0f, 0.0f, 0.0f,
                                  0.0f}));
  EXPECT_EQ(ProxyDeviceTestAccess::Underruns(*proxy), 1u);
  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();
}

TEST(ProxyIOTest, AbsorbsLateWritesWithoutGapsAfterPreroll) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);
  scenario.Start("speaker");
  scenario.dispatch.DrainAll();

  // Produce 512-frame blocks and consume 256-frame blocks. Delay every
  // eighth write by a target cycle, including during the first second.
  const auto writeBlock = [&](int block) {
    scenario.Write("speaker", std::vector<Float32>(1024, block / 1024.0f));
  };
  writeBlock(1);
  writeBlock(2);
  for (int cycle = 0; cycle < 1200; ++cycle) {
    SetFakeHostTime(std::llround(cycle * 256.0 * AudioGetHostClockFrequency() /
                                 48000.0));
    const auto output = scenario.ReadTarget("speaker", {512}, 0.0f);
    ASSERT_EQ(output.buffers[0],
              std::vector<Float32>(512, (cycle / 2 + 1) / 1024.0f))
        << "cycle " << cycle;
    if (cycle % 16 == 2) {
      writeBlock(cycle / 2 + 2);
    } else if (cycle % 2 == 1 && cycle % 16 != 1) {
      writeBlock(cycle / 2 + 3);
    }
  }
  EXPECT_EQ(ProxyDeviceTestAccess::Underruns(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::OverrunSamples(*proxy), 0u);
  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();
}

TEST(ProxyIOTest, AccountsForOverrunsAndPeriodicCounters) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);
  scenario.Start("speaker");

  scenario.dispatch.DrainAll();
  const auto capacity = ProxyDeviceTestAccess::RingCapacity(*proxy);
  ASSERT_EQ(capacity, 8192u * 2u);
  std::vector<Float32> samples(capacity + 7, 0.5f);
  scenario.Write("speaker", samples);
  EXPECT_EQ(ProxyDeviceTestAccess::RingCount(*proxy), capacity);
  EXPECT_EQ(ProxyDeviceTestAccess::OverrunSamples(*proxy), 7u);
  EXPECT_EQ(ProxyDeviceTestAccess::WriteCalls(*proxy), 1u);
  EXPECT_EQ(ProxyDeviceTestAccess::WriteSamples(*proxy), capacity + 7);
  EXPECT_EQ(ProxyDeviceTestAccess::MaxWriteChunk(*proxy), capacity + 7);

  for (size_t call = 0; call < 500; ++call) {
    ASSERT_EQ(scenario.ReadTarget("speaker", {0}).status, noErr);
  }
  EXPECT_EQ(ProxyDeviceTestAccess::IOProcCalls(*proxy), 500u);
  EXPECT_EQ(ProxyDeviceTestAccess::RingFillMinimum(*proxy), SIZE_MAX);
  EXPECT_EQ(ProxyDeviceTestAccess::RingFillMaximum(*proxy), 0u);
  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();
}

TEST(ProxyIOTest, AnchorsClockAdvancesPeriodsAndResetsEverySession) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);

  SetFakeHostTime(100);
  scenario.Start("speaker");
  Float64 sampleTime = -1;
  UInt64 hostTime = 0;
  UInt64 seed = 0;
  ASSERT_EQ(proxy->GetZeroTimeStampImpl(0, &sampleTime, &hostTime, &seed),
            noErr);
  EXPECT_DOUBLE_EQ(sampleTime, 0);
  EXPECT_EQ(hostTime, 100u);
  EXPECT_EQ(seed, 1u);

  const auto timeAt = [](UInt64 frame) -> UInt64 {
    return 100 + std::llround(frame * AudioGetHostClockFrequency() / 48000.0);
  };
  SetFakeHostTime(timeAt(128));
  ASSERT_EQ(proxy->GetZeroTimeStampImpl(0, &sampleTime, &hostTime, &seed), noErr);
  EXPECT_EQ(hostTime, 100u);
  scenario.dispatch.DrainAll();

  // Registration took 256 frames. The first callback starts at frame 256,
  // and the callback at 16128 spans the first period boundary.
  for (UInt64 frame = 256; frame < 16384; frame += 512) {
    SetFakeHostTime(timeAt(frame));
    ASSERT_EQ(scenario.ReadTarget("speaker", {1024}).status, noErr);
    ASSERT_EQ(proxy->GetZeroTimeStampImpl(0, &sampleTime, &hostTime, &seed), noErr);
    EXPECT_DOUBLE_EQ(sampleTime, 0);
    EXPECT_EQ(hostTime, 100u);
  }
  EXPECT_EQ(ProxyDeviceTestAccess::FramesRead(*proxy), 16384u);
  for (UInt64 period = 1; period <= 4; ++period) {
    const auto boundary = period * 16384;
    SetFakeHostTime(timeAt(boundary + 256));
    ASSERT_EQ(scenario.ReadTarget("speaker", {32768}).status, noErr);
    ASSERT_EQ(proxy->GetZeroTimeStampImpl(0, &sampleTime, &hostTime, &seed), noErr);
    EXPECT_DOUBLE_EQ(sampleTime, boundary);
    EXPECT_NEAR(hostTime, timeAt(boundary), 1);
  }

  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();
  EXPECT_EQ(ProxyDeviceTestAccess::FramesRead(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::Underruns(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::IOProcCalls(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::OverrunSamples(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::Timestamp(*proxy).readTimestamp_, 0u);

  SetFakeHostTime(400);
  scenario.Start("speaker");
  EXPECT_EQ(ProxyDeviceTestAccess::WriteCalls(*proxy), 0u);
  EXPECT_EQ(ProxyDeviceTestAccess::RingCount(*proxy), 0u);
  ASSERT_EQ(proxy->GetZeroTimeStampImpl(0, &sampleTime, &hostTime, &seed),
            noErr);
  EXPECT_EQ(hostTime, 400u);
  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();
}

TEST(ProxyIOTest, LateCallbacksAfterShutdownAreSilentAndCleanupIsBalanced) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = scenario.CreateProxy("speaker");
  ASSERT_NE(proxy, nullptr);
  scenario.Start("speaker");
  scenario.dispatch.DrainAll();
  scenario.Write("speaker", {0.5f, -0.5f, 0.25f, -0.25f});
  scenario.Stop("speaker");
  scenario.dispatch.DrainAll();

  const auto late = scenario.hardware.InvokeLastDestroyedIOProc(
      scenario.DeviceID("speaker"), {4, 2}, 1.0f);
  EXPECT_EQ(late.status, noErr);
  EXPECT_EQ(late.buffers[0], (std::vector<Float32>(4, 0.0f)));
  EXPECT_EQ(late.buffers[1], (std::vector<Float32>(2, 0.0f)));
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::CreateIOProc),
      1u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StartIOProc),
      1u);
  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StopIOProc),
      1u);
  EXPECT_EQ(scenario.hardware.CallCount(
                FakeAudioHardware::Operation::DestroyIOProc),
            1u);
}

TEST(ProxyIOTest, DestructorStopsAndDestroysAnOutstandingIOProc) {
  ProxyAudioScenario scenario;
  scenario.AddDevice("speaker");
  auto proxy = ProxyDevice::Create(scenario.DeviceID("speaker"),
                                   scenario.context);
  ASSERT_NE(proxy, nullptr);
  ASSERT_EQ(proxy->OnStartIO(), noErr);
  scenario.dispatch.DrainAll();
  proxy.reset();

  EXPECT_EQ(
      scenario.hardware.CallCount(FakeAudioHardware::Operation::StopIOProc),
      1u);
  EXPECT_EQ(scenario.hardware.CallCount(
                FakeAudioHardware::Operation::DestroyIOProc),
            1u);
}

}  // namespace
}  // namespace ProxyAudio::Test
