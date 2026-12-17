// Copyright (c) 2026 Tap Turtle
// See LICENSE for license details.

#pragma once

#include <CoreAudio/AudioHardware.h>
#include <MacTypes.h>

#include <aspl/Context.hpp>
#include <aspl/Device.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "ProxyObject.hpp"
#include "ProxyProperty.hpp"
#include "RingBuffer.hpp"

namespace ProxyAudio {

namespace Test {
class ProxyDeviceTestAccess;
}

struct ZeroTimestamp {
  // Host-based timestamp of the last time the read(s) looped over the virtual
  // ring buffer.
  UInt64 readTimestamp_ = 0;
  // Index of the number of loops that have occurred.
  UInt64 zeroTimestampPeriodIndex_ = 0;
};

struct ProxyDevice;

// Explicit specialization MUST come before ProxyDevice inherits from
// ProxyObject<ProxyDevice> Otherwise BaseTraits<ProxyDevice> gets instantiated
// with the default template.
template <>
struct BaseTraits<ProxyDevice> {
  typedef aspl::Device BaseType;
  typedef aspl::DeviceParameters ParametersType;
};

static constexpr AudioObjectPropertyAddress DeviceLatencyAddress = {
    .mSelector = kAudioDevicePropertyLatency,
    .mScope = kAudioObjectPropertyScopeOutput,
    .mElement = kAudioObjectPropertyElementMain};

static constexpr AudioObjectPropertyAddress DeviceSampleRateAddress = {
    .mSelector = kAudioDevicePropertyNominalSampleRate,
    .mScope = kAudioObjectPropertyScopeGlobal,
    .mElement = kAudioObjectPropertyElementMain};

static constexpr AudioObjectPropertyAddress DeviceAvailableSampleRatesAddress =
    {.mSelector = kAudioDevicePropertyAvailableNominalSampleRates,
     .mScope = kAudioObjectPropertyScopeGlobal,
     .mElement = kAudioObjectPropertyElementMain};

// A aspl::Device which clones all of the Audio Object properties from the
// target device on creation.
class ProxyDevice : public ProxyObject<ProxyDevice>,
                    public aspl::IORequestHandler,
                    public aspl::ControlRequestHandler {
  friend struct ProxyObject<ProxyDevice>;
  friend class Test::ProxyDeviceTestAccess;

  struct private_tag {};

 protected:
  static aspl::DeviceParameters GetParameters(
      const AudioObjectID targetDeviceID,
      std::shared_ptr<const aspl::Context> context);

 public:
  static std::shared_ptr<ProxyDevice> Create(
      const AudioObjectID targetObjectID,
      std::shared_ptr<const aspl::Context> context);

  explicit ProxyDevice(private_tag,
                       const AudioObjectID targetObjectID,
                       std::shared_ptr<const aspl::Context> context);

  virtual ~ProxyDevice();

  // Get the version of the proxy device (IE driver version).
  CFStringRef GetVersion() const;

  // ControlRequestHandler overrides -- manage target device IOProc lifecycle.
  OSStatus OnStartIO() override;
  void OnStopIO() override;

  // IORequestHandler override -- buffer incoming mixed audio for target device.
  void OnWriteMixedOutput(const std::shared_ptr<aspl::Stream>& stream,
                          Float64 zeroTimestamp,
                          Float64 timestamp,
                          const void* bytes,
                          UInt32 bytesCount) override;

  // Override the device clock using the target IOProc's local read times.
  OSStatus GetZeroTimeStampImpl(UInt32 clientID,
                                Float64* outSampleTime,
                                UInt64* outHostTime,
                                UInt64* outSeed) override;

  // The proxy owns the mixed-output path. Do not rely on libASPL's deferred
  // stream-count bookkeeping when HAL asks whether it should run that path.
  OSStatus WillDoIOOperationImpl(UInt32 clientID,
                                 UInt32 operationID,
                                 Boolean* outWillDo,
                                 Boolean* outWillDoInPlace) override;

 protected:
  // Adds all streams from the target device to the proxy device
  // as proxy streams.
  void AddProxyStreams();

  void ReplaceProxyStreams(const std::vector<AudioObjectID>& outputStreams);

  // Remove all streams from the proxy device.
  void RemoveStreams();

  // Refresh formats in place or replace a changed output topology.
  // A failed target read must leave the existing streams installed.
  bool RefreshProxyStreams();

  // Applies a rate change while HAL has stopped I/O for a configuration
  // change. Existing streams are refreshed in place when possible.
  OSStatus ApplySampleRateChange(Float64 value);

  // Propagate system-initiated proxy rate changes to the target before
  // refreshing streams from its new format.
  OSStatus SetNominalSampleRateImpl(Float64 rate) override;

  ProxyProperty<Float64> sampleRateProxy_;

 private:
  // CoreAudio IOProc callback registered on the target hardware device.
  // Reads buffered audio from the ring buffer and writes it to the target
  // device's output buffers. Fills with silence on underrun.
  static OSStatus TargetIOProc(AudioObjectID inDevice,
                               const AudioTimeStamp* inNow,
                               const AudioBufferList* inInputData,
                               const AudioTimeStamp* inInputTime,
                               AudioBufferList* outOutputData,
                               const AudioTimeStamp* inOutputTime,
                               void* inClientData);

  // Ring buffer that decouples the proxy device's I/O cycle from the target
  // device's I/O cycle. Stores Float32 samples so that volume / mute
  // processing can be applied in the float domain before playback.
  // Written by OnWriteMixedOutput (producer), read by TargetIOProc (consumer).
  std::unique_ptr<RingBuffer<Float32>> ringBuffer_;

  // Protects short-lived state transitions only; never hold this across a
  // CoreAudio call.
  std::mutex targetIOLifecycleMutex_;
  dispatch_queue_t targetIOLifecycleQueue_ = nullptr;

  // IOProc ID registered on the target device. Non-null while streaming.
  AudioDeviceIOProcID ioProcID_ = nullptr;

  // The ring accepts writes even while target registration is pending.
  std::atomic<bool> targetIORunning_{false};

  // Target callbacks emit silence until the ring has a startup reserve.
  std::atomic<bool> targetIOPreroll_{false};
  std::atomic<bool> targetIOStopping_{false};

  // Identifies the active target-I/O session. A delayed AudioDeviceStart()
  // result from an old session must not change the state of a new one.
  std::atomic<UInt64> targetIOGeneration_{0};

  // Number of interleaved channels per frame for the current output format.
  UInt32 outputChannelsPerFrame_ = 0;

  // --- Device clock state -------------------------------------------------

  // The zero-timestamp of the device.
  std::atomic<ZeroTimestamp> zts_;

  // Convert registration delay and partial periods to the session timeline.
  Float64 ticksPerFrame_ = 0;
  UInt64 firstCallbackFrame_ = 0;

  // Cumulative frames read since the start of streaming.
  std::atomic<UInt64> totalFramesRead_;

  // Prevent the target's rate-change notification from recursively applying
  // the same reconfiguration while this proxy is setting that target rate.
  std::atomic<bool> sampleRateChangeInProgress_{false};

  // Diagnostic counters, updated on the IOProc thread and periodically
  // published to the tracer. Not used for correctness.
  UInt64 underrunCount_ = 0;
  UInt64 ioProcCallCount_ = 0;

  // Overrun counter on the producer (OnWriteMixedOutput) side.
  std::atomic<UInt64> overrunSampleCount_{0};
  std::atomic<UInt64> writeCallCount_{0};
  std::atomic<UInt64> writeSampleCount_{0};
  std::atomic<UInt32> maxWriteChunkSamples_{0};

  // Ring-fill tracking across the current reporting interval.
  size_t ringFillMin_ = SIZE_MAX;
  size_t ringFillMax_ = 0;
};

}  // namespace ProxyAudio
