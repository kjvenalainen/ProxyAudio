// Copyright (c) libASPL authors
// Licensed under MIT

#include <CoreAudio/AudioHardwareBase.h>
#include <CoreAudio/AudioServerPlugIn.h>

// Include type_traits before libASPL headers to ensure std::is_trivial is
// available when libASPL's DoubleBuffer.hpp is parsed (it uses std::is_trivial
// without including it)
#include <aspl/Driver.hpp>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "AudioObjectUtils.hpp"
#include "CFUtils.hpp"
#include "CommonProperties.hpp"
#include "Dispatch.hpp"
#include "Error.hpp"
#include "PropertyChangedNotifier.hpp"
#include "ProxyDevice.hpp"
#include "ProxyProperty.hpp"
#include "Tracer.hpp"
#include "Utils.hpp"

namespace {

// Sinewave.
constexpr UInt32 SineFrequency = 500;

// Stream format.
constexpr UInt32 SampleRate = 44100;
constexpr UInt32 ChannelCount = 2;

// The manager reads this read-only property from the AudioPlugIn object after
// resolving it by bundle identifier. It deliberately returns a property list,
// rather than a bare version string, so the protocol can evolve safely.
constexpr AudioObjectPropertySelector DriverVersionProperty = 'VRSN';
constexpr char DriverStatusStorageKey[] =
    "com.tapturtle.proxyaudio.driver-status.v1";
constexpr SInt64 DriverStatusSchemaVersion = 1;
constexpr SInt64 DriverStatusProtocolVersion = 1;
constexpr auto DeviceCreationTimeout = std::chrono::seconds(5);

class DriverStatus {
 public:
  DriverStatus()
      : instanceID_(CreateInstanceID()), startedAtUnixMs_(CurrentUnixMs()) {}

  // The returned property list follows the Core Foundation Create Rule. The
  // caller (libASPL) owns it and releases it after sending it to the client.
  CFPropertyListRef CreatePropertyList() const {
    auto* status = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
    if (!status) {
      return nullptr;
    }

    SetInteger(status, CFSTR("schemaVersion"), DriverStatusSchemaVersion);
    SetInteger(status, CFSTR("protocolVersion"), DriverStatusProtocolVersion);
    SetString(status, CFSTR("bundleIdentifier"), PROXY_AUDIO_DRIVER_IDENTIFIER);
    SetString(status, CFSTR("driverVersion"), PROXY_AUDIO_DRIVER_VERSION);
    SetString(status, CFSTR("buildVersion"), PROXY_AUDIO_DRIVER_BUILD_VERSION);
    SetString(status, CFSTR("instanceID"), instanceID_);
    SetInteger(status, CFSTR("startedAtUnixMs"), startedAtUnixMs_);
    CFDictionarySetValue(status, CFSTR("live"),
                         initialized_.load(std::memory_order_acquire)
                             ? kCFBooleanTrue
                             : kCFBooleanFalse);
    CFDictionarySetValue(status, CFSTR("state"),
                         initialized_.load(std::memory_order_acquire)
                             ? CFSTR("ready")
                             : CFSTR("initializing"));

    const void* capabilities[] = {CFSTR("status-v1")};
    auto* capabilityList = CFArrayCreate(kCFAllocatorDefault, capabilities, 1,
                                         &kCFTypeArrayCallBacks);
    if (capabilityList) {
      CFDictionarySetValue(status, CFSTR("capabilities"), capabilityList);
      CFRelease(capabilityList);
    }

    return status;
  }

  void MarkInitialized() {
    initialized_.store(true, std::memory_order_release);
  }

  bool WriteToStorage(const std::shared_ptr<aspl::Storage>& storage) const {
    const auto status = CreatePropertyList();
    if (!status) {
      return false;
    }

    const auto didWrite = storage->WriteCustom(DriverStatusStorageKey, status);
    CFRelease(status);
    return didWrite;
  }

 private:
  static std::string CreateInstanceID() {
    auto* uuid = CFUUIDCreate(kCFAllocatorDefault);
    if (!uuid) {
      return "";
    }

    auto* string = CFUUIDCreateString(kCFAllocatorDefault, uuid);
    CFRelease(uuid);
    if (!string) {
      return "";
    }

    const auto result = ProxyAudio::StringFromCFStringRef(string);
    CFRelease(string);
    return result;
  }

  static SInt64 CurrentUnixMs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  }

  static void SetInteger(CFMutableDictionaryRef dictionary,
                         CFStringRef key,
                         SInt64 value) {
    auto* number =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
    if (number) {
      CFDictionarySetValue(dictionary, key, number);
      CFRelease(number);
    }
  }

  static void SetString(CFMutableDictionaryRef dictionary,
                        CFStringRef key,
                        const std::string& value) {
    auto* string = CFStringCreateWithCString(kCFAllocatorDefault, value.c_str(),
                                             kCFStringEncodingUTF8);
    if (string) {
      CFDictionarySetValue(dictionary, key, string);
      CFRelease(string);
    }
  }

  const std::string instanceID_;
  const SInt64 startedAtUnixMs_;
  std::atomic<bool> initialized_{false};
};

class DriverHandler : public aspl::DriverRequestHandler {
 public:
  // This lightweight constructor is used by the reconciliation tests. The
  // production driver also supplies storage and status reporting below.
  DriverHandler(std::shared_ptr<aspl::Context> context,
                std::shared_ptr<aspl::Plugin> plugin)
      : DriverHandler(std::move(context), std::move(plugin), nullptr, nullptr) {
  }

  DriverHandler(std::shared_ptr<aspl::Context> context,
                std::shared_ptr<aspl::Plugin> plugin,
                std::shared_ptr<aspl::Storage> storage,
                std::shared_ptr<DriverStatus> driverStatus)
      : context_(context),
        plugin_(plugin),
        storage_(storage),
        driverStatus_(driverStatus) {}

  // Invoked when HAL performs asynchrnous initialization.
  OSStatus OnInitialize() override {
    if (driverStatus_) {
      driverStatus_->MarkInitialized();
      if (storage_ && !driverStatus_->WriteToStorage(storage_)) {
        ProxyAudio::Tracer::FromTracer(context_->Tracer)
            ->Message(ProxyAudio::Tracer::Warn,
                      "DriverHandler:OnInitialize() Failed to write driver "
                      "status to storage");
      }
    }

    // Listener registration and discovery are synchronous CoreAudio calls.
    // Keep them off this callback because HAL holds internal locks here.
    const auto context = context_;
    const auto plugin = plugin_;
    const auto reconciliationState = reconciliationState_;
    const auto listenerState = listenerState_;
    ProxyAudio::DispatchAsync(^() {
      try {
        std::weak_ptr<SystemDeviceListenerState> weakListenerState =
            listenerState;
        auto notifier =
            std::make_unique<ProxyAudio::PropertyChangedNotifier>(
                kAudioObjectSystemObject, context,
                AudioObjectPropertyAddress{
                    kAudioHardwarePropertyDevices,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain,
                },
                [context, plugin, reconciliationState,
                 weakListenerState]() {
                  if (weakListenerState.lock()) {
                    ScheduleDeviceReconciliation(context, plugin,
                                                 reconciliationState);
                  }
                });
        {
          std::lock_guard lock(listenerState->mutex);
          listenerState->notifier = std::move(notifier);
        }
      } catch (const std::exception& e) {
        ProxyAudio::Tracer::FromTracer(context->Tracer)
            ->Message(ProxyAudio::Tracer::Error,
                      "DriverHandler:OnInitialize() Failed to register "
                      "device-list listener: %s",
                      e.what());
      } catch (...) {
        ProxyAudio::Tracer::FromTracer(context->Tracer)
            ->Message(ProxyAudio::Tracer::Error,
                      "DriverHandler:OnInitialize() Failed to register "
                      "device-list listener");
      }
      ScheduleDeviceReconciliation(context, plugin, reconciliationState);
    });

    return kAudioHardwareNoError;
  }

 private:
  struct SystemDeviceListenerState {
    std::mutex mutex;
    std::unique_ptr<ProxyAudio::PropertyChangedNotifier> notifier;
  };

  struct DeviceReconciliationState {
    std::atomic<bool> isRunning{false};
    std::atomic<bool> rescanRequested{false};
  };

  static void ScheduleDeviceReconciliation(
      const std::shared_ptr<aspl::Context>& context,
      const std::shared_ptr<aspl::Plugin>& plugin,
      const std::shared_ptr<DeviceReconciliationState>& state) {
    if (state->isRunning.exchange(true, std::memory_order_acq_rel)) {
      state->rescanRequested.store(true, std::memory_order_release);
      ProxyAudio::Tracer::FromTracer(context->Tracer)
          ->Message(ProxyAudio::Tracer::Info,
                    "DriverHandler:ScheduleDeviceReconciliation() "
                    "coalescing a device-list change");
      return;
    }

    // These parameters are references. Copy the shared pointers into local
    // values before creating the dispatch block so the queued work does not
    // retain references to this stack frame.
    const auto contextCopy = context;
    const auto pluginCopy = plugin;
    const auto stateCopy = state;
    ProxyAudio::DispatchAsync(^() {
      try {
        AddDevices(contextCopy, pluginCopy);
      } catch (const std::exception& e) {
        ProxyAudio::Tracer::FromTracer(contextCopy->Tracer)
            ->Message(ProxyAudio::Tracer::Error,
                      "DriverHandler:ScheduleDeviceReconciliation() "
                      "unexpected failure: %s",
                      e.what());
      } catch (...) {
        ProxyAudio::Tracer::FromTracer(contextCopy->Tracer)
            ->Message(ProxyAudio::Tracer::Error,
                      "DriverHandler:ScheduleDeviceReconciliation() "
                      "unknown failure");
      }

      stateCopy->isRunning.store(false, std::memory_order_release);
      if (stateCopy->rescanRequested.exchange(false,
                                               std::memory_order_acq_rel)) {
        ProxyAudio::Tracer::FromTracer(contextCopy->Tracer)
            ->Message(ProxyAudio::Tracer::Info,
                      "DriverHandler:ScheduleDeviceReconciliation() "
                      "running coalesced device-list scan");
        ScheduleDeviceReconciliation(contextCopy, pluginCopy, stateCopy);
      }
    });
  }

  static void AddDevices(std::shared_ptr<aspl::Context> context,
                         std::shared_ptr<aspl::Plugin> plugin) {
    const auto& tracer = ProxyAudio::Tracer::FromTracer(context->Tracer);

    // Note all of our current proxy devices.
    const auto proxyDeviceCount = plugin->GetDeviceCount();
    // (targetDeviceID, deviceUID)
    std::vector<std::shared_ptr<ProxyAudio::ProxyDevice>> proxyDevices(
        proxyDeviceCount);
    for (auto i = 0; i < proxyDeviceCount; i++) {
      proxyDevices[i] = std::static_pointer_cast<ProxyAudio::ProxyDevice>(
          plugin->GetDeviceByIndex(i));
    }

    try {
      // Track whether we need to notify HAL that the properties have changed.
      bool changedDevices = false;

      auto systemOutputDevices =
          ProxyAudio::EnumerateAudioOutputDevices(context);
      tracer->Message(ProxyAudio::Tracer::Info,
                      "DriverHandler:AddDevices(): Found %zu output devices, "
                      "%zu current proxy devices",
                      systemOutputDevices.size(), proxyDevices.size());

      // For any proxy device that no longer has a target device, remove it.
      for (auto proxyDevice : proxyDevices) {
        if (std::find(systemOutputDevices.begin(), systemOutputDevices.end(),
                      proxyDevice->GetTargetObjectID()) ==
            systemOutputDevices.end()) {
          tracer->Message(
              ProxyAudio::Tracer::Info,
              "DriverHandler:AddDevices(): Removing proxy device: %u",
              proxyDevice->GetTargetObjectID());

          plugin->RemoveDevice(proxyDevice, false);
          changedDevices = true;
        }
      }

      auto proxyTargetDevicesToAdd = std::vector<AudioObjectID>();
      for (auto deviceID : systemOutputDevices) {
        try {
          // Skip proxy devices.
          const auto deviceUID = ProxyAudio::SafeValueOr<std::string>(
              [deviceID]() {
                return ProxyAudio::GetDeviceUIDProperty(deviceID);
              },
              "", ProxyAudio::Tracer::FromTracer(context->Tracer).get());
          auto deviceName = ProxyAudio::SafeValueOr<std::string>(
              [deviceID]() {
                return ProxyAudio::GetDeviceNameProperty(deviceID);
              },
              "UNKNOWN", ProxyAudio::Tracer::FromTracer(context->Tracer).get());
          if (deviceUID.find(ProxyAudio::PROXY_DEVICE_SUFFIX) !=
              std::string::npos) {
            tracer->Message(
                ProxyAudio::Tracer::Info,
                "DriverHandler:AddDevices(): Skipping proxy device: %u - %s",
                deviceID, deviceName.c_str());

            continue;
          }

          // If a device already has a proxy device, skip it.
          if (std::find_if(
                  proxyDevices.begin(), proxyDevices.end(),
                  [deviceID](const std::shared_ptr<ProxyAudio::ProxyDevice>&
                                 proxyDevice) {
                    return proxyDevice->GetTargetObjectID() == deviceID;
                  }) != proxyDevices.end()) {
            tracer->Message(
                ProxyAudio::Tracer::Info,
                "DriverHandler:AddDevices(): Skipping device: %u - %s",
                deviceID, deviceName.c_str());

            continue;
          }

          const auto outputStreams =
              ProxyAudio::GetPropertyData<std::vector<AudioObjectID>>(
                  deviceID,
                  {
                      .mSelector = kAudioDevicePropertyStreams,
                      .mScope = kAudioObjectPropertyScopeOutput,
                      .mElement = kAudioObjectPropertyElementMain,
                  },
                  {});

          // The data path has one interleaved Float32 ring buffer. Do not
          // expose a proxy for a target whose stream topology or format cannot
          // be represented safely; a visible device that fails when selected
          // is much harder to diagnose than an explicit compatibility log.
          if (IsSupportedOutputConfiguration(deviceID, outputStreams,
                                             context)) {
            tracer->Message(
                ProxyAudio::Tracer::Info,
                "DriverHandler:AddDevices(): Adding output device: %u - %s",
                deviceID, deviceName.c_str());

            proxyTargetDevicesToAdd.push_back(deviceID);
          }
        } catch (const ProxyAudio::OSStatusError& e) {
          tracer->Message(
              ProxyAudio::Tracer::Warn,
              "DriverHandler:AddDevices(): Failed to add device %u: %s",
              deviceID, e.what());
        } catch (...) {
          tracer->Message(ProxyAudio::Tracer::Warn,
                          "DriverHandler:AddDevices(): Generic exception "
                          "failed to add device %u",
                          deviceID);
        }
      }

      if (!proxyTargetDevicesToAdd.empty()) {
        // CoreAudio property calls made while constructing a proxy can stall
        // indefinitely for a device that is still enumerated but unresponsive.
        // Do not use std::async here: destroying its future can wait for the
        // worker, undoing any timeout in the caller.
        std::vector<std::future<std::shared_ptr<ProxyAudio::ProxyDevice>>>
            proxyDevicesFutures;
        for (auto deviceID : proxyTargetDevicesToAdd) {
          auto task = std::packaged_task<
              std::shared_ptr<ProxyAudio::ProxyDevice>()>([deviceID, context]() {
            return ProxyAudio::ProxyDevice::Create(deviceID, context);
          });
          proxyDevicesFutures.push_back(task.get_future());
          std::thread(std::move(task)).detach();
        }

        const auto creationDeadline =
            std::chrono::steady_clock::now() + DeviceCreationTimeout;
        for (size_t index = 0; index < proxyDevicesFutures.size(); ++index) {
          auto& future = proxyDevicesFutures[index];
          try {
            if (future.wait_until(creationDeadline) !=
                std::future_status::ready) {
              tracer->Message(
                  ProxyAudio::Tracer::Warn,
                  "DriverHandler:AddDevices(): Timed out creating proxy for "
                  "device %u after %lld seconds; skipping it for this scan",
                  proxyTargetDevicesToAdd[index],
                  static_cast<long long>(DeviceCreationTimeout.count()));
              continue;
            }

            auto proxyDevice = future.get();
            if (proxyDevice) {
              plugin->AddDevice(std::move(proxyDevice), false);
              changedDevices = true;
            }
          } catch (const std::exception& e) {
            tracer->Message(
                ProxyAudio::Tracer::Error,
                "DriverHandler:AddDevices(): Failed to create a proxy device: "
                "%s",
                e.what());
          } catch (...) {
            tracer->Message(
                ProxyAudio::Tracer::Error,
                "DriverHandler:AddDevices(): Failed to create a proxy device "
                "with an unknown error");
          }
        }
      }

      if (changedDevices) {
        // Notify HAL only once for the changes.
        plugin->NotifyPropertiesChanged(
            {kAudioObjectPropertyOwnedObjects, kAudioPlugInPropertyDeviceList});
      }
    } catch (const ProxyAudio::OSStatusError& e) {
      tracer->Message(ProxyAudio::Tracer::Error,
                      "DriverHandler:AddDevices(): Failed to add devices: %s",
                      e.what());
    }
  }

  static bool IsSupportedOutputConfiguration(
      AudioObjectID deviceID,
      const std::vector<AudioObjectID>& outputStreams,
      std::shared_ptr<aspl::Context> context) {
    const auto tracer = ProxyAudio::Tracer::FromTracer(context->Tracer);
    if (outputStreams.size() != 1) {
      tracer->Message(
          ProxyAudio::Tracer::Warn,
          "DriverHandler:IsSupportedOutputConfiguration() Skipping device "
          "%u: expected one output stream, found %zu",
          deviceID, outputStreams.size());
      return false;
    }

    const auto format = ProxyAudio::GetFormatProperty(outputStreams.front());
    const bool isCanonicalFloat =
        format.mFormatID == kAudioFormatLinearPCM &&
        (format.mFormatFlags & kAudioFormatFlagIsFloat) != 0 &&
        (format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0 &&
        format.mBitsPerChannel == 32 && format.mFramesPerPacket == 1 &&
        format.mChannelsPerFrame > 0 &&
        format.mBytesPerFrame == format.mChannelsPerFrame * sizeof(Float32) &&
        format.mBytesPerPacket == format.mBytesPerFrame;
    if (!isCanonicalFloat) {
      ProxyAudio::Tracer::FromTracer(context->Tracer)
          ->Message(ProxyAudio::Tracer::Warn,
                    "DriverHandler:IsSupportedOutputConfiguration() Skipping "
                    "device %u: unsupported output format %s; expected "
                    "interleaved 32-bit float LPCM",
                    deviceID, ProxyAudio::ToString(format).c_str());
      return false;
    }

    return true;
  }

  std::shared_ptr<aspl::Context> context_;
  std::shared_ptr<aspl::Plugin> plugin_;
  std::shared_ptr<aspl::Storage> storage_;
  std::shared_ptr<DriverStatus> driverStatus_;
  std::shared_ptr<SystemDeviceListenerState> listenerState_ =
      std::make_shared<SystemDeviceListenerState>();
  std::shared_ptr<DeviceReconciliationState> reconciliationState_ =
      std::make_shared<DeviceReconciliationState>();
};

std::shared_ptr<aspl::Driver> CreateProxyAudioDriver() {
  auto tracer = std::make_shared<ProxyAudio::Tracer>(
      ProxyAudio::Tracer::Mode::Syslog, ProxyAudio::Tracer::Style::Hierarchical,
      ProxyAudio::Tracer::Level::Info);

  // Create context, shared between all other objects.
  auto context = std::make_shared<aspl::Context>(tracer);

  // Create plugin object, the root of the object hierarchy. Don't add any
  // devices yet.
  auto plugin = std::make_shared<aspl::Plugin>(context);
  auto driverStatus = std::make_shared<DriverStatus>();
  plugin->RegisterCustomProperty(DriverVersionProperty,
                                 [driverStatus]() -> CFPropertyListRef {
                                   return driverStatus->CreatePropertyList();
                                 });

  // Create driver, the top-level entry point.
  // Driver owns plugin object and thus the whole object hierarchy,
  // and provides C interface for HAL.
  auto driver = std::make_shared<aspl::Driver>(context, plugin);
  auto driverHandler = std::make_shared<DriverHandler>(
      context, plugin, driver->GetStorage(), driverStatus);
  driver->SetDriverHandler(std::move(driverHandler));

  return driver;
}

}  // namespace

extern "C" void* ProxyAudioEntryPoint(CFAllocatorRef allocator,
                                      CFUUIDRef typeUUID) {
  // The UUID of the plug-in type (443ABAB8-E7B3-491A-B985-BEB9187030DB).
  if (!CFEqual(typeUUID, kAudioServerPlugInTypeUUID)) {
    return nullptr;
  }

  // Store shared pointer to the driver to keep it alive.
  static std::shared_ptr<aspl::Driver> driver = CreateProxyAudioDriver();

  return driver->GetReference();
}
