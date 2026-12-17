// Copyright (c) 2026 Tap Turtle
// See LICENSE for license details.

#include "ProxyDevice.hpp"

#include <CoreAudio/AudioHardware.h>
#include <CoreAudio/HostTime.h>
#include <CoreFoundation/CFBundle.h>
#include <MacTypes.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

#include "AudioObjectUtils.hpp"
#include "CommonProperties.hpp"
#include "Dispatch.hpp"
#include "Error.hpp"
#include "HostTime.hpp"
#include "MuteControl.hpp"
#include "ProxyMuteControl.hpp"
#include "ProxyStream.hpp"
#include "ProxyVolumeControl.hpp"
#include "Tracer.hpp"
#include "Utils.hpp"
#include "VolumeControl.hpp"
#include "aspl/VolumeControl.hpp"

namespace ProxyAudio {

// Number of audio frames the ring buffer can hold.
static constexpr UInt32 kRingBufferFrameCount = 8192;

// This is the period advertised by the proxy and used to model its clock.
static constexpr UInt32 kProxyZeroTimeStampPeriod = 16384;

static UInt32 GetDeviceLatencySafely(const AudioObjectID targetDeviceID) {
  try {
    // First try to get the latency from the target device on output scope.
    return ProxyAudio::GetPropertyData<UInt32>(
        targetDeviceID,
        {
            .mSelector = kAudioDevicePropertyLatency,
            .mScope = kAudioObjectPropertyScopeOutput,
            .mElement = kAudioObjectPropertyElementMain,
        },
        {});
  } catch (const OSStatusError& e) {
    // Swallow the error and try the next scope.
  }
  try {
    // If that fails, try to get the latency from the target device on input
    // scope.
    return ProxyAudio::GetPropertyData<UInt32>(
        targetDeviceID,
        {
            .mSelector = kAudioDevicePropertyLatency,
            .mScope = kAudioObjectPropertyScopeInput,
            .mElement = kAudioObjectPropertyElementMain,
        },
        {});
  } catch (const OSStatusError& e) {
    // Swallow the error.
  }

  return 0;
}

aspl::DeviceParameters ProxyDevice::GetParameters(
    const AudioObjectID targetDeviceID,
    std::shared_ptr<const aspl::Context> context) {
  try {
    const auto latency = GetDeviceLatencySafely(targetDeviceID);

    const auto latencyWithBuffer =
        latency > std::numeric_limits<UInt32>::max() - kRingBufferFrameCount
            ? std::numeric_limits<UInt32>::max()
            : latency + kRingBufferFrameCount;

    const auto deviceName = GetDeviceNameProperty(targetDeviceID);
    const auto deviceNameHash =
        std::to_string(std::hash<std::string>()(deviceName));

    aspl::DeviceParameters parameters{
        .Name = deviceName + " (Proxy)",
        .DeviceUID =
            SafeValueOr<std::string>(
                [targetDeviceID]() {
                  return GetDeviceUIDProperty(targetDeviceID);
                },
                deviceNameHash,
                ProxyAudio::Tracer::FromTracer(context->Tracer).get()) +
            PROXY_DEVICE_SUFFIX,
        .ModelUID = SafeValueOr<std::string>(
                        [targetDeviceID]() {
                          return GetDeviceModelUIDProperty(targetDeviceID);
                        },
                        deviceNameHash,
                        ProxyAudio::Tracer::FromTracer(context->Tracer).get()) +
                    PROXY_DEVICE_SUFFIX,
        .CanBeDefault = GetDeviceCanBeDefaultProperty(targetDeviceID),
        .CanBeDefaultForSystemSounds =
            GetDeviceCanBeDefaultForSystemSoundsProperty(targetDeviceID),
        .SampleRate = GetDeviceSampleRateProperty(targetDeviceID),
        .Latency = latencyWithBuffer,
        .ZeroTimeStampPeriod = kProxyZeroTimeStampPeriod,
        .EnableMixing = true,
    };

    ProxyAudio::Tracer::FromTracer(context->Tracer)
        ->Message(
            ProxyAudio::Tracer::Info,
            "ProxyDevice:GetParameters() Device latency: %u, with buffer: %u",
            latency, latencyWithBuffer);

    return parameters;
  } catch (const OSStatusError& e) {
    ProxyAudio::Tracer::FromTracer(context->Tracer)
        ->Message(ProxyAudio::Tracer::Error,
                  "ProxyDevice:GetParameters() Failed to get parameters for "
                  "device %u: "
                  "%s",
                  targetDeviceID, e.what());

    throw e;
  }
}

std::shared_ptr<ProxyDevice> ProxyDevice::Create(
    const AudioObjectID targetObjectID,
    std::shared_ptr<const aspl::Context> context) {
  try {
    auto proxyDevice =
        std::make_shared<ProxyDevice>(private_tag(), targetObjectID, context);
    proxyDevice->AddProxyStreams();
    return proxyDevice;
  } catch (const std::runtime_error& e) {
    ProxyAudio::Tracer::FromTracer(context->Tracer)
        ->Message(ProxyAudio::Tracer::Error,
                  "ProxyDevice:Create() Failed to create proxy device: %s",
                  e.what());

    return nullptr;
  }
}

ProxyDevice::ProxyDevice(private_tag,
                         const AudioObjectID targetObjectID,
                         std::shared_ptr<const aspl::Context> context)
    : ProxyObject<ProxyDevice>(targetObjectID,
                               context,
                               GetParameters(targetObjectID, context)),
      sampleRateProxy_(
          targetObjectID,
          context,
          DeviceSampleRateAddress,
          [this](const Float64& value) {
            if (sampleRateChangeInProgress_.load(std::memory_order_acquire)) {
              return;
            }

            // Property listeners can run on a CoreAudio-owned thread. Retain
            // the device and request the HAL configuration change elsewhere.
            const auto self =
                std::static_pointer_cast<ProxyDevice>(shared_from_this());
            ProxyAudio::DispatchAsync(^() {
              const OSStatus status = self->SetNominalSampleRateAsync(value);
              if (status != noErr) {
                ProxyAudio::Tracer::FromTracer(self->GetContext()->Tracer)
                    ->Message(ProxyAudio::Tracer::Error,
                              "ProxyDevice:sampleRateProxy_() Failed to "
                              "request sample rate %.0f: %d",
                              value, static_cast<int>(status));
              }
            });
          },
          [this]() { return this->GetNominalSampleRate(); }) {
  ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
      ->Message(ProxyAudio::Tracer::Info,
                "ProxyDevice:ProxyDevice() Creating proxy for object: %u",
                targetObjectID);

  const auto targetDeviceClass = GetClassIdProperty(targetObjectID);
  if (targetDeviceClass != kAudioDeviceClassID) {
    throw OSStatusError(kAudioHardwareBadObjectError,
                        {
                            .mSelector = kAudioObjectPropertyClass,
                            .mScope = kAudioObjectPropertyScopeGlobal,
                            .mElement = kAudioObjectPropertyElementMain,
                        });
  }

  const auto availableSampleRates =
      ProxyAudio::GetPropertyData<std::vector<AudioValueRange>>(
          GetTargetObjectID(), DeviceAvailableSampleRatesAddress, {});

  ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
      ->Message(ProxyAudio::Tracer::Info,
                "ProxyDevice:ProxyDevice() Available sample rates: %s",
                ToString(availableSampleRates).c_str());

  auto status = SetAvailableSampleRatesImpl(availableSampleRates);
  if (status != noErr) {
    ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
        ->Message(ProxyAudio::Tracer::Error,
                  "ProxyDevice:ProxyDevice() Failed to set available sample "
                  "rates: %s",
                  status);
  }

  // The constructor only initializes the proxy's cached value. Do not use the
  // override here: it is reserved for HAL-approved configuration changes and
  // refreshes streams after the target device has reached the new rate.
  status = aspl::Device::SetNominalSampleRateImpl(sampleRateProxy_.GetValue());
  if (status != noErr) {
    ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
        ->Message(ProxyAudio::Tracer::Error,
                  "ProxyDevice:ProxyDevice() Failed to set nominal sample "
                  "rate: %s",
                  status);
  }

  RegisterCustomProperty(kAudioObjectPropertyFirmwareVersion, *this,
                         &ProxyDevice::GetVersion);
}

ProxyDevice::~ProxyDevice() {
  ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
      ->Message(ProxyAudio::Tracer::Info,
                "ProxyDevice::~ProxyDevice() Destroying proxy for device: %u",
                GetTargetObjectID());

  // Signal both the producer and consumer to stop accessing the ring buffer.
  targetIORunning_.store(false, std::memory_order_release);
  targetIOPreroll_.store(false, std::memory_order_release);

  if (ioProcID_ != nullptr) {
    // AudioDeviceStop is synchronous -- after it returns the IOProc is
    // guaranteed to no longer be executing.
    AudioDeviceStop(GetTargetObjectID(), ioProcID_);
    AudioDeviceDestroyIOProcID(GetTargetObjectID(), ioProcID_);
    ioProcID_ = nullptr;
  }

  ringBuffer_.reset();
  if (targetIOLifecycleQueue_) {
#if !OS_OBJECT_USE_OBJC
    dispatch_release(targetIOLifecycleQueue_);
#endif
    targetIOLifecycleQueue_ = nullptr;
  }
}

CFStringRef ProxyDevice::GetVersion() const {
  // The plug-in executes inside coreaudiod, so CFBundleGetMainBundle() would
  // identify coreaudiod rather than ProxyAudio. Resolve our bundle explicitly.
  auto* bundle =
      CFBundleGetBundleWithIdentifier(CFSTR("com.TapTurtle.ProxyAudio"));
  if (!bundle) {
    return CFStringCreateWithCString(kCFAllocatorDefault, "",
                                     kCFStringEncodingUTF8);
  }

  auto* version = CFBundleGetValueForInfoDictionaryKey(
      bundle, CFSTR("CFBundleShortVersionString"));
  if (!version || CFGetTypeID(version) != CFStringGetTypeID()) {
    return CFStringCreateWithCString(kCFAllocatorDefault, "",
                                     kCFStringEncodingUTF8);
  }

  return static_cast<CFStringRef>(CFRetain(version));
}

void ProxyDevice::AddProxyStreams() {
  auto outputStreams = ProxyAudio::GetPropertyData<std::vector<AudioObjectID>>(
      GetTargetObjectID(),
      {
          .mSelector = kAudioDevicePropertyStreams,
          .mScope = kAudioObjectPropertyScopeOutput,
          .mElement = kAudioObjectPropertyElementMain,
      },
      {});

  ReplaceProxyStreams(outputStreams);

  // Proxy device handles its own I/O and control requests.
  // The device owns these handler roles itself. Use the non-owning overloads
  // so the handler slots do not form a shared_ptr cycle back to this device.
  SetIOHandler(this);
  SetControlHandler(this);
}

void ProxyDevice::ReplaceProxyStreams(
    const std::vector<AudioObjectID>& outputStreams) {
  struct Output {
    std::shared_ptr<ProxyStream> stream;
    std::shared_ptr<aspl::VolumeControl> volume;
    std::shared_ptr<aspl::MuteControl> mute;
  };

  // Finish all fallible target reads before modifying the published device.
  // Only the configuration thread commits changes to libASPL.
  const auto target = GetTargetObjectID();
  const auto context = GetContext();
  const auto uid = GetDeviceUID();
  const auto parent = std::static_pointer_cast<aspl::Device>(shared_from_this());
  const auto outputs = RunWithTimeout(
      [target, context, uid, parent, outputStreams]() {
        const auto controls = ProxyAudio::GetPropertyData<std::vector<AudioObjectID>>(
            target, {kAudioObjectPropertyControlList,
                     kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain},
            {});
        const auto volumeID = GetControlId(
            kAudioVolumeControlClassID, kAudioDevicePropertyScopeOutput, controls);
        const auto muteID = GetControlId(
            kAudioMuteControlClassID, kAudioDevicePropertyScopeOutput, controls);

        std::vector<Output> pending;
        for (const auto id : outputStreams) {
          Output output;
          output.stream = std::make_shared<ProxyStream>(id, context, parent);
          if (output.stream->GetDirection() != aspl::Direction::Output) {
            throw OSStatusError(kAudioDeviceUnsupportedFormatError);
          }
          if (volumeID != kAudioObjectUnknown) {
            output.volume = std::make_shared<ProxyVolumeControl>(volumeID, context);
          } else {
            output.volume = std::make_shared<VolumeControl>(
                context, VolumeControlParameters{
                    .Scope = kAudioObjectPropertyScopeOutput,
                    .StorageKey = "VOLUME_" + uid + "_" + std::to_string(id)});
          }
          if (muteID != kAudioObjectUnknown) {
            output.mute = std::make_shared<ProxyMuteControl>(muteID, context);
          } else {
            output.mute = std::make_shared<MuteControl>(
                context, MuteControlParameters{
                    .Scope = kAudioObjectPropertyScopeOutput,
                    .StorageKey = "MUTE_" + uid + "_" + std::to_string(id)});
          }
          output.stream->AttachVolumeControl(output.volume);
          output.stream->AttachMuteControl(output.mute);
          pending.push_back(std::move(output));
        }
        return pending;
      },
      std::chrono::milliseconds(500));

  RemoveStreams();
  for (const auto& output : outputs) {
    AddStreamAsync(output.stream);
    AddVolumeControlAsync(output.volume);
    AddMuteControlAsync(output.mute);
  }
}

void ProxyDevice::RemoveStreams() {
  ProxyAudio::Tracer::FromTracer(this->GetContext()->Tracer)
      ->Message(ProxyAudio::Tracer::Info,
                "ProxyDevice:RemoveStreams() Removing streams");

  while (GetStreamCount(aspl::Direction::Input) > 0) {
    auto stream = GetStreamByIndex(aspl::Direction::Input, 0);
    if (stream) {
      RemoveStreamAsync(stream);
    }
  }

  while (GetStreamCount(aspl::Direction::Output) > 0) {
    auto stream = GetStreamByIndex(aspl::Direction::Output, 0);
    if (stream) {
      RemoveStreamAsync(stream);
    }
  }

  // Remove all volume and mute controls.
  while (GetVolumeControlCount(kAudioObjectPropertyScopeInput) > 0) {
    auto volumeControl =
        GetVolumeControlByIndex(kAudioObjectPropertyScopeInput, 0);
    if (volumeControl) {
      RemoveVolumeControlAsync(volumeControl);
    }
  }

  while (GetVolumeControlCount(kAudioObjectPropertyScopeOutput) > 0) {
    auto volumeControl =
        GetVolumeControlByIndex(kAudioObjectPropertyScopeOutput, 0);
    if (volumeControl) {
      RemoveVolumeControlAsync(volumeControl);
    }
  }

  while (GetMuteControlCount(kAudioObjectPropertyScopeInput) > 0) {
    auto muteControl = GetMuteControlByIndex(kAudioObjectPropertyScopeInput, 0);
    if (muteControl) {
      RemoveMuteControlAsync(muteControl);
    }
  }

  while (GetMuteControlCount(kAudioObjectPropertyScopeOutput) > 0) {
    auto muteControl =
        GetMuteControlByIndex(kAudioObjectPropertyScopeOutput, 0);
    if (muteControl) {
      RemoveMuteControlAsync(muteControl);
    }
  }
}

bool ProxyDevice::RefreshProxyStreams() {
  try {
    const auto targetDeviceID = GetTargetObjectID();
    const auto targetStreamIDs = RunWithTimeout(
        [targetDeviceID]() {
          return ProxyAudio::GetPropertyData<std::vector<AudioObjectID>>(
              targetDeviceID,
              {
                  .mSelector = kAudioDevicePropertyStreams,
                  .mScope = kAudioObjectPropertyScopeOutput,
                  .mElement = kAudioObjectPropertyElementMain,
              },
              {});
        },
        std::chrono::milliseconds(500));

    // The playback ring supports one interleaved output stream, just as
    // required during device discovery.
    if (targetStreamIDs.size() != 1) {
      return false;
    }
    const auto id = targetStreamIDs.front();
    auto stream = std::dynamic_pointer_cast<ProxyStream>(
        GetStreamByIndex(aspl::Direction::Output, 0));
    if (stream && stream->GetTargetObjectID() == id) {
      const auto params = ProxyStream::GetParameters(id, GetContext());
      if (params.Direction == stream->GetDirection() &&
          params.StartingChannel == stream->GetStartingChannel()) {
        return stream->ApplyParameters(params) == noErr;
      }
    }

    ReplaceProxyStreams(targetStreamIDs);
    return true;
  } catch (...) {
    return false;
  }
}

// ---------------------------------------------------------------------------
// ControlRequestHandler: target device IOProc lifecycle
// ---------------------------------------------------------------------------

OSStatus ProxyDevice::OnStartIO() {
  auto tracer = ProxyAudio::Tracer::FromTracer(GetContext()->Tracer);
  tracer->Message(Tracer::Info, "ProxyDevice::OnStartIO() Starting I/O");
  if (targetIOStopping_.load(std::memory_order_acquire)) {
    tracer->Message(Tracer::Warn,
                    "ProxyDevice::OnStartIO() Previous target stop is still "
                    "in progress");
    return kAudioHardwareNotRunningError;
  }

  targetIORunning_.store(false, std::memory_order_release);
  targetIOPreroll_.store(false, std::memory_order_release);

  // Determine the output stream format so we know the channel layout.
  auto outputStream = GetStreamByIndex(aspl::Direction::Output, 0);
  if (!outputStream) {
    tracer->Message(Tracer::Error,
                    "ProxyDevice::OnStartIO() No output stream found");
    return kAudioHardwareNotRunningError;
  }

  const auto format = outputStream->GetPhysicalFormat();
  outputChannelsPerFrame_ = format.mChannelsPerFrame;

  if (!std::isfinite(format.mSampleRate) || format.mSampleRate <= 0 ||
      outputChannelsPerFrame_ == 0) {
    tracer->Message(
        Tracer::Error,
        "ProxyDevice::OnStartIO() Invalid output rate or channel count");
    return kAudioHardwareNotRunningError;
  }

  // The ring buffer stores Float32 samples so that volume / mute processing
  // can operate in the float domain.  Verify the stream uses Float32.
  const bool isCanonicalFloat =
      format.mFormatID == kAudioFormatLinearPCM &&
      (format.mFormatFlags & kAudioFormatFlagIsFloat) != 0 &&
      (format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0 &&
      format.mBitsPerChannel == 32 && format.mFramesPerPacket == 1 &&
      format.mBytesPerFrame == outputChannelsPerFrame_ * sizeof(Float32) &&
      format.mBytesPerPacket == format.mBytesPerFrame;
  if (!isCanonicalFloat) {
    tracer->Message(
        Tracer::Error,
        "ProxyDevice::OnStartIO() Unsupported output format: %s. Expected "
        "interleaved 32-bit float LPCM.",
        ToString(format).c_str());
    return kAudioHardwareNotRunningError;
  }

  zts_.store({}, std::memory_order_release);
  totalFramesRead_.store(0, std::memory_order_release);
  underrunCount_ = 0;
  ioProcCallCount_ = 0;
  overrunSampleCount_.store(0, std::memory_order_relaxed);
  writeCallCount_.store(0, std::memory_order_relaxed);
  writeSampleCount_.store(0, std::memory_order_relaxed);
  maxWriteChunkSamples_.store(0, std::memory_order_relaxed);
  ringFillMin_ = SIZE_MAX;
  ringFillMax_ = 0;

  // Create a ring buffer large enough for kRingBufferFrameCount frames.
  // Each frame has outputChannelsPerFrame_ Float32 samples.
  const size_t capacitySamples =
      static_cast<size_t>(kRingBufferFrameCount) * outputChannelsPerFrame_;
  ringBuffer_ = std::make_unique<RingBuffer<Float32>>(capacitySamples);

  {
    std::lock_guard lifecycleLock(targetIOLifecycleMutex_);
    if (!targetIOLifecycleQueue_) {
      targetIOLifecycleQueue_ = dispatch_queue_create(
          "com.tapturtle.proxyaudio.target-io", DISPATCH_QUEUE_SERIAL);
    }
  }
  if (!targetIOLifecycleQueue_) {
    ringBuffer_.reset();
    return kAudioHardwareUnspecifiedError;
  }

  tracer->Message(Tracer::Info,
                  "ProxyDevice::OnStartIO() Ring buffer created: "
                  "capacity=%zu samples, "
                  "channels=%u, sampleRate=%.0f",
                  capacitySamples, outputChannelsPerFrame_, format.mSampleRate);

  // Target registration and start can block in CoreAudio. Keep both calls off
  // the HAL callback path. Accept the first mix immediately and publish a
  // single sample-zero anchor before the asynchronous target start.
  ticksPerFrame_ = AudioGetHostClockFrequency() / format.mSampleRate;
  zts_.store({CurrentHostTime(), 0}, std::memory_order_release);
  targetIOPreroll_.store(true, std::memory_order_release);
  targetIORunning_.store(true, std::memory_order_release);
  const auto generation =
      targetIOGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
  const auto targetDeviceID = GetTargetObjectID();
  const auto self = std::static_pointer_cast<ProxyDevice>(shared_from_this());
  DispatchAsync(targetIOLifecycleQueue_, ^() {
    auto startTracer =
        ProxyAudio::Tracer::FromTracer(self->GetContext()->Tracer);
    AudioDeviceIOProcID ioProcID = nullptr;
    const OSStatus createStatus = AudioDeviceCreateIOProcID(
        targetDeviceID, TargetIOProc, self.get(), &ioProcID);
    if (createStatus != noErr) {
      startTracer->Message(
          Tracer::Error,
          "ProxyDevice::TargetIOStartTask() AudioDeviceCreateIOProcID "
          "returned: %d",
          static_cast<int>(createStatus));
      std::lock_guard lifecycleLock(self->targetIOLifecycleMutex_);
      if (self->targetIOGeneration_.load(std::memory_order_acquire) ==
          generation) {
        // A HAL write may still be in flight. Leave storage to OnStopIO.
        self->targetIORunning_.store(false, std::memory_order_release);
      }
      return;
    }

    bool isStale = false;
    {
      std::lock_guard lifecycleLock(self->targetIOLifecycleMutex_);
      if (self->targetIOGeneration_.load(std::memory_order_acquire) !=
          generation) {
        isStale = true;
      } else {
        self->ioProcID_ = ioProcID;
      }
    }
    if (isStale) {
      AudioDeviceDestroyIOProcID(targetDeviceID, ioProcID);
      return;
    }

    startTracer->Message(Tracer::Info,
                         "ProxyDevice::TargetIOStartTask() Starting target "
                         "IOProc on device %u",
                         targetDeviceID);

    const OSStatus startStatus = AudioDeviceStart(targetDeviceID, ioProcID);
    if (startStatus != noErr) {
      startTracer->Message(
          Tracer::Error,
          "ProxyDevice::TargetIOStartTask() AudioDeviceStart returned: %d",
          static_cast<int>(startStatus));
      bool shouldCleanUp = false;
      {
        std::lock_guard lifecycleLock(self->targetIOLifecycleMutex_);
        if (self->targetIOGeneration_.load(std::memory_order_acquire) ==
                generation &&
            self->ioProcID_ == ioProcID) {
          self->targetIORunning_.store(false, std::memory_order_release);
          self->targetIOPreroll_.store(false, std::memory_order_release);
          self->ioProcID_ = nullptr;
          self->targetIOStopping_.store(true, std::memory_order_release);
          shouldCleanUp = true;
        }
      }
      if (shouldCleanUp) {
        AudioDeviceStop(targetDeviceID, ioProcID);
        AudioDeviceDestroyIOProcID(targetDeviceID, ioProcID);
        std::lock_guard lifecycleLock(self->targetIOLifecycleMutex_);
        if (self->ioProcID_ == nullptr) {
          // Keep storage alive for any concurrent HAL write.
          self->targetIOStopping_.store(false, std::memory_order_release);
        }
      }
      return;
    }

    startTracer->Message(Tracer::Info,
                         "ProxyDevice::TargetIOStartTask() AudioDeviceStart "
                         "returned for device %u",
                         targetDeviceID);
  });

  tracer->Message(Tracer::Info,
                  "ProxyDevice::OnStartIO() Target IOProc start queued on "
                  "device %u",
                  targetDeviceID);
  return kAudioHardwareNoError;
}

void ProxyDevice::OnStopIO() {
  auto tracer = ProxyAudio::Tracer::FromTracer(GetContext()->Tracer);
  tracer->Message(Tracer::Info, "ProxyDevice::OnStopIO() Stopping I/O");

  // Signal both the producer and consumer to stop accessing the ring buffer.
  AudioDeviceIOProcID ioProcID = nullptr;
  {
    std::lock_guard lifecycleLock(targetIOLifecycleMutex_);
    targetIORunning_.store(false, std::memory_order_release);
    targetIOPreroll_.store(false, std::memory_order_release);
    targetIOGeneration_.fetch_add(1, std::memory_order_acq_rel);
    ioProcID = ioProcID_;
    ioProcID_ = nullptr;
    if (ioProcID) {
      targetIOStopping_.store(true, std::memory_order_release);
    }
  }

  if (ioProcID != nullptr) {
    // Keep the device and ring buffer alive until CoreAudio confirms that its
    // callback has stopped. The HAL stop callback itself returns immediately.
    const auto self = std::static_pointer_cast<ProxyDevice>(shared_from_this());
    const auto targetDeviceID = GetTargetObjectID();
    DispatchAsync(targetIOLifecycleQueue_, ^() {
      AudioDeviceStop(targetDeviceID, ioProcID);
      AudioDeviceDestroyIOProcID(targetDeviceID, ioProcID);
      ProxyAudio::Tracer::FromTracer(self->GetContext()->Tracer)
          ->Message(
              Tracer::Info,
              "ProxyDevice::OnStopIO() Final stats: calls=%llu, "
              "underruns=%llu, overrunSamples=%llu",
              static_cast<unsigned long long>(self->ioProcCallCount_),
              static_cast<unsigned long long>(self->underrunCount_),
              static_cast<unsigned long long>(
                  self->overrunSampleCount_.load(std::memory_order_relaxed)));
      self->ringBuffer_.reset();
      self->zts_.store({}, std::memory_order_release);
      self->totalFramesRead_.store(0, std::memory_order_release);
      self->underrunCount_ = 0;
      self->ioProcCallCount_ = 0;
      self->overrunSampleCount_.store(0, std::memory_order_relaxed);
      self->writeCallCount_.store(0, std::memory_order_relaxed);
      self->writeSampleCount_.store(0, std::memory_order_relaxed);
      self->maxWriteChunkSamples_.store(0, std::memory_order_relaxed);
      self->ringFillMin_ = SIZE_MAX;
      self->ringFillMax_ = 0;
      self->targetIOStopping_.store(false, std::memory_order_release);
    });
    tracer->Message(Tracer::Info,
                    "ProxyDevice::OnStopIO() Target IOProc stop queued");
  } else if (!targetIOStopping_.load(std::memory_order_acquire)) {
    // A queued IOProc creation observes the changed generation and destroys
    // its newly created IOProc without starting it.
    ringBuffer_.reset();
    zts_.store({}, std::memory_order_release);
    totalFramesRead_.store(0, std::memory_order_release);
    underrunCount_ = 0;
    ioProcCallCount_ = 0;
    overrunSampleCount_.store(0, std::memory_order_relaxed);
    writeCallCount_.store(0, std::memory_order_relaxed);
    writeSampleCount_.store(0, std::memory_order_relaxed);
    maxWriteChunkSamples_.store(0, std::memory_order_relaxed);
    ringFillMin_ = SIZE_MAX;
    ringFillMax_ = 0;
    tracer->Message(
        Tracer::Info,
        "ProxyDevice::OnStopIO() Final stats: calls=%llu, underruns=%llu, "
        "overrunSamples=%llu",
        static_cast<unsigned long long>(ioProcCallCount_),
        static_cast<unsigned long long>(underrunCount_),
        static_cast<unsigned long long>(
            overrunSampleCount_.load(std::memory_order_relaxed)));
  }
}

// ---------------------------------------------------------------------------
// Device clock: model local TargetIOProc ring-buffer read times
// ---------------------------------------------------------------------------
//
// The startup anchor is local, like NullAudio. TargetIOProc supplies the local
// time that advances this fixed-rate, 16384-frame timeline. The target
// callback's input and output AudioTimeStamps are intentionally ignored.

OSStatus ProxyDevice::GetZeroTimeStampImpl(UInt32 clientID,
                                           Float64* outSampleTime,
                                           UInt64* outHostTime,
                                           UInt64* outSeed) {
  const auto zts = zts_.load(std::memory_order_acquire);

  *outSampleTime = static_cast<Float64>(zts.zeroTimestampPeriodIndex_ *
                                        kProxyZeroTimeStampPeriod);
  *outHostTime = zts.readTimestamp_;
  *outSeed = 1;

  return kAudioHardwareNoError;
}

OSStatus ProxyDevice::WillDoIOOperationImpl(UInt32 clientID,
                                            UInt32 operationID,
                                            Boolean* outWillDo,
                                            Boolean* outWillDoInPlace) {
  switch (operationID) {
    case kAudioServerPlugInIOOperationProcessMix:
    case kAudioServerPlugInIOOperationWriteMix:
      // AddStreamAsync() exposes the stream synchronously but updates
      // libASPL's numOutputStreams_ counter in a later configuration change.
      // The proxy must accept the mix path as soon as its output stream is
      // visible to HAL, otherwise HAL never calls OnWriteMixedOutput().
      *outWillDo = true;
      *outWillDoInPlace = true;
      return kAudioHardwareNoError;

    default:
      return aspl::Device::WillDoIOOperationImpl(clientID, operationID,
                                                 outWillDo, outWillDoInPlace);
  }
}

// ---------------------------------------------------------------------------
// IORequestHandler: buffer incoming mixed audio for the target device
// ---------------------------------------------------------------------------

void ProxyDevice::OnWriteMixedOutput(
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    const void* bytes,
    UInt32 bytesCount) {
  if (!targetIORunning_.load(std::memory_order_acquire) || !ringBuffer_) {
    return;
  }

  // The native format is verified as Float32 in OnStartIO, so we can
  // safely reinterpret the incoming bytes as Float32 samples.
  const auto* samples = static_cast<const Float32*>(bytes);
  const size_t sampleCount = bytesCount / sizeof(Float32);

  // Write as much as possible into the ring buffer. If it overflows, Write
  // returns fewer samples than requested and we track the dropped count.
  const size_t written = ringBuffer_->Write(samples, sampleCount);
  const auto callCount =
      writeCallCount_.fetch_add(1, std::memory_order_relaxed) + 1;
  writeSampleCount_.fetch_add(sampleCount, std::memory_order_relaxed);

  const auto chunk = static_cast<UInt32>(sampleCount);
  UInt32 prevMax = maxWriteChunkSamples_.load(std::memory_order_relaxed);
  while (chunk > prevMax && !maxWriteChunkSamples_.compare_exchange_weak(
                                prevMax, chunk, std::memory_order_relaxed)) {
  }

  if (written < sampleCount) {
    const size_t dropped = sampleCount - written;
    overrunSampleCount_.fetch_add(dropped, std::memory_order_relaxed);
    if (callCount % 100 == 1) {
      ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
          ->Message(ProxyAudio::Tracer::Info,
                    "ProxyDevice::OnWriteMixedOutput() Overrun: dropped %zu "
                    "of %zu samples (ring fill=%zu/%zu)",
                    dropped, sampleCount, ringBuffer_->GetCount(),
                    ringBuffer_->GetCapacity());
    }
  }
}

// ---------------------------------------------------------------------------
// Target device IOProc callback (runs on CoreAudio realtime thread)
// ---------------------------------------------------------------------------

OSStatus ProxyDevice::TargetIOProc(AudioObjectID inDevice,
                                   const AudioTimeStamp* inNow,
                                   const AudioBufferList* inInputData,
                                   const AudioTimeStamp* inInputTime,
                                   AudioBufferList* outOutputData,
                                   const AudioTimeStamp* inOutputTime,
                                   void* inClientData) {
  auto* self = static_cast<ProxyDevice*>(inClientData);

  // If streaming has been torn down, or the ring buffer is gone, output
  // silence to avoid noise on the target device.
  if (!self->targetIORunning_.load(std::memory_order_acquire) ||
      !self->ringBuffer_) {
    for (UInt32 i = 0; i < outOutputData->mNumberBuffers; i++) {
      memset(outOutputData->mBuffers[i].mData, 0,
             outOutputData->mBuffers[i].mDataByteSize);
    }
    return noErr;
  }

  ++self->ioProcCallCount_;

  // The target callback supplies the proxy clock's host-time source. Its
  // AudioTimeStamps belong to the target timebase, so use the local host clock.
  const UInt64 readHostTime = CurrentHostTime();

  size_t callbackSamples = 0;
  for (UInt32 i = 0; i < outOutputData->mNumberBuffers; ++i) {
    callbackSamples += outOutputData->mBuffers[i].mDataByteSize / sizeof(Float32);
  }
  const auto fillBefore = self->ringBuffer_->GetCount();
  bool isPreroll = self->targetIOPreroll_.load(std::memory_order_acquire);
  if (isPreroll && callbackSamples > 0) {
    // Wait for at least two target cycles and 1024 frames (~21 ms at
    // 48 kHz). Leave the first samples queued while the producer catches up.
    const size_t minimumSamples = 1024 * self->outputChannelsPerFrame_;
    const auto threshold = std::min(self->ringBuffer_->GetCapacity(),
                                    std::max(2 * callbackSamples, minimumSamples));
    if (fillBefore >= threshold) {
      isPreroll = false;
      self->targetIOPreroll_.store(false, std::memory_order_release);
    }
  }
  if (!isPreroll) {
    if (fillBefore < self->ringFillMin_)
      self->ringFillMin_ = fillBefore;
    if (fillBefore > self->ringFillMax_)
      self->ringFillMax_ = fillBefore;
  }

  // Fill every output buffer with silence during preroll. The proxy clock
  // still advances below so HAL sees timestamps for these initial buffers.
  // During normal streaming, read buffered audio and pad underruns with zero.
  UInt32 underrunSamplesThisCall = 0;
  const UInt64 framesReadThisCall =
      callbackSamples / self->outputChannelsPerFrame_;
  for (UInt32 i = 0; i < outOutputData->mNumberBuffers; i++) {
    auto& buf = outOutputData->mBuffers[i];
    const UInt32 samplesNeeded = buf.mDataByteSize / sizeof(Float32);
    if (isPreroll) {
      memset(buf.mData, 0, buf.mDataByteSize);
    } else {
      auto* dest = static_cast<Float32*>(buf.mData);
      const size_t samplesRead = self->ringBuffer_->Read(dest, samplesNeeded);

      if (samplesRead < samplesNeeded) {
        // Underrun -- pad the remainder with silence.
        memset(dest + samplesRead, 0,
               (samplesNeeded - samplesRead) * sizeof(Float32));
        underrunSamplesThisCall += samplesNeeded - samplesRead;
      }
    }
  }

  // readHostTime describes the START of this callback. Account for the
  // registration delay once, without moving the sample-zero anchor. Then
  // follow the target's actual cadence, including silent preroll callbacks.
  const auto previousFrames =
      self->totalFramesRead_.fetch_add(framesReadThisCall);
  const auto last = self->zts_.load(std::memory_order_acquire);
  if (previousFrames == 0) {
    self->firstCallbackFrame_ = std::llround(
        (readHostTime - last.readTimestamp_) / self->ticksPerFrame_);
  }
  const auto frame = self->firstCallbackFrame_ + previousFrames;
  const auto period = frame / kProxyZeroTimeStampPeriod;
  if (framesReadThisCall && period > last.zeroTimestampPeriodIndex_) {
    // A variable-sized callback may start past the exact period boundary.
    const UInt64 excessTicks = std::llround(
        (frame % kProxyZeroTimeStampPeriod) * self->ticksPerFrame_);
    if (readHostTime > excessTicks &&
        readHostTime - excessTicks > last.readTimestamp_) {
      self->zts_.store({readHostTime - excessTicks, period},
                       std::memory_order_release);
    }
  }

  if (underrunSamplesThisCall > 0) {
    ++self->underrunCount_;
    if (self->underrunCount_ % 20 == 1) {
      ProxyAudio::Tracer::FromTracer(self->GetContext()->Tracer)
          ->Message(ProxyAudio::Tracer::Info,
                    "ProxyDevice::TargetIOProc() Underrun: %u samples short, "
                    "total underruns=%llu (ring fill=%zu/%zu)",
                    underrunSamplesThisCall,
                    static_cast<unsigned long long>(self->underrunCount_),
                    self->ringBuffer_->GetCount(),
                    self->ringBuffer_->GetCapacity());
    }
  }

  // Periodically log overall streaming health.
  if (self->ioProcCallCount_ % 500 == 0) {
    const UInt64 overruns =
        self->overrunSampleCount_.load(std::memory_order_relaxed);
    const UInt64 writeCalls =
        self->writeCallCount_.load(std::memory_order_relaxed);
    const UInt64 writeSamples =
        self->writeSampleCount_.load(std::memory_order_relaxed);
    const UInt32 maxChunk =
        self->maxWriteChunkSamples_.load(std::memory_order_relaxed);
    const size_t fillMin = self->ringFillMin_;
    const size_t fillMax = self->ringFillMax_;
    ProxyAudio::Tracer::FromTracer(self->GetContext()->Tracer)
        ->Message(
            ProxyAudio::Tracer::Info,
            "ProxyDevice::TargetIOProc() Stats: calls=%llu underruns=%llu "
            "overrunSamples=%llu ringFill=%zu/%zu ringMin=%zu ringMax=%zu "
            "writeCalls=%llu writeSamples=%llu maxWriteChunk=%u",
            static_cast<unsigned long long>(self->ioProcCallCount_),
            static_cast<unsigned long long>(self->underrunCount_),
            static_cast<unsigned long long>(overruns),
            self->ringBuffer_->GetCount(), self->ringBuffer_->GetCapacity(),
            fillMin, fillMax, static_cast<unsigned long long>(writeCalls),
            static_cast<unsigned long long>(writeSamples), maxChunk);

    // Reset per-interval extremes.
    self->ringFillMin_ = SIZE_MAX;
    self->ringFillMax_ = 0;
  }

  return noErr;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

OSStatus ProxyDevice::SetNominalSampleRateImpl(Float64 rate) {
  // SetNominalSampleRateAsync arranges for this to run from HAL's
  // PerformConfigurationChange callback, after outstanding I/O has stopped.
  return ApplySampleRateChange(rate);
}

OSStatus ProxyDevice::ApplySampleRateChange(Float64 value) {
  // A target change notification can be delivered synchronously while we set
  // its property. It describes the same transition, so only the outer change
  // applies the new device and stream state.
  if (sampleRateChangeInProgress_.exchange(true, std::memory_order_acq_rel)) {
    return aspl::Device::SetNominalSampleRateImpl(value);
  }

  const auto clearInProgress = [this]() {
    sampleRateChangeInProgress_.store(false, std::memory_order_release);
  };
  const auto previousRate = aspl::Device::GetNominalSampleRate();

  try {
    // A client may have changed the proxy rate, in which case the target must
    // be changed first. For a target property notification it is already at
    // the requested rate and this is a no-op.
    if (sampleRateProxy_.GetValue() != value) {
      sampleRateProxy_.SetValue(value);
      if (sampleRateProxy_.GetValue() != value) {
        clearInProgress();
        return kAudioDeviceUnsupportedFormatError;
      }
    }

    // Samples and timestamps from the old rate must not cross into the new
    // target format. The HAL performs the corresponding stop/start cycle.
    targetIORunning_.store(false, std::memory_order_release);
    zts_.store({}, std::memory_order_release);

    const OSStatus status = aspl::Device::SetNominalSampleRateImpl(value);

    if (status == noErr && !RefreshProxyStreams()) {
      ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
          ->Message(Tracer::Warn,
                    "ProxyDevice:ApplySampleRateChange() Target stream "
                    "refresh failed; rejecting rate "
                    "transition");
      aspl::Device::SetNominalSampleRateImpl(previousRate);
      try {
        sampleRateProxy_.SetValue(previousRate);
      } catch (...) {
        // The target may be unavailable; keep the local proxy state coherent.
      }
      clearInProgress();
      return kAudioDeviceUnsupportedFormatError;
    }

    // Do not call PropertiesChanged here. HAL compares the device and stream
    // properties after PerformConfigurationChange returns, just as NullAudio
    // relies on it to publish nominal-rate and stream-format changes.

    clearInProgress();
    return status;
  } catch (const OSStatusError& e) {
    clearInProgress();
    return e.GetStatus();
  } catch (...) {
    clearInProgress();
    return kAudioHardwareUnspecifiedError;
  }
}

}  // namespace ProxyAudio
