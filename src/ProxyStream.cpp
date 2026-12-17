// Copyright (c) 2026 Tap Turtle
// See LICENSE for license details.

#include "ProxyStream.hpp"

#include "CommonProperties.hpp"
#include "Dispatch.hpp"
#include "Error.hpp"
#include "Tracer.hpp"

#include <chrono>

namespace ProxyAudio {

aspl::StreamParameters ProxyStream::GetParameters(
    const AudioObjectID targetStreamID,
    std::shared_ptr<const aspl::Context> context) {
  try {
    // Target stream property calls are synchronous CoreAudio calls. Keep the
    // entire snapshot bounded because this path also runs during a HAL
    // configuration change.
    const auto parameters = RunWithTimeout(
        [targetStreamID]() {
          return aspl::StreamParameters{
              .Direction = GetDirectionProperty(targetStreamID),
              .StartingChannel = GetStartingChannelProperty(targetStreamID),
              .Format = GetFormatProperty(targetStreamID),
              .Latency = GetLatencyProperty(targetStreamID),
          };
        },
        std::chrono::milliseconds(500));

    ProxyAudio::Tracer::FromTracer(context->Tracer)
        ->Message(
            ProxyAudio::Tracer::Info,
            "ProxyStream:GetParameters() Target stream: %u, Direction: %s, "
            "StartingChannel: %u, "
            "Format: %s, Latency: %u",
            targetStreamID,
            parameters.Direction == aspl::Direction::Output ? "Output"
                                                            : "Input",
            parameters.StartingChannel, ToString(parameters.Format).c_str(),
            parameters.Latency);

    return parameters;
  } catch (const OSStatusError& e) {
    ProxyAudio::Tracer::FromTracer(context->Tracer)
        ->Message(
            ProxyAudio::Tracer::Error,
            "ProxyStream:GetParameters() Failed to get target parameters: "
            "%s",
            e.what());

    throw e;
  }
}

ProxyStream::ProxyStream(const AudioObjectID targetObjectID,
                         std::shared_ptr<const aspl::Context> context,
                         std::shared_ptr<aspl::Device> parentDevice)
    : ProxyObject<ProxyStream>(targetObjectID,
                               context,
                               parentDevice,
                               GetParameters(targetObjectID, context)) {
  ProxyAudio::Tracer::FromTracer(GetContext()->Tracer)
      ->Message(ProxyAudio::Tracer::Info,
                "ProxyStream:ProxyStream() Creating proxy for object: %u",
                targetObjectID);
}

OSStatus ProxyStream::ApplyParameters(const aspl::StreamParameters& parameters) {
  auto status = SetLatencyImpl(parameters.Latency);
  if (status != noErr) {
    return status;
  }

  status = SetPhysicalFormatImpl(parameters.Format);
  if (status != noErr) {
    return status;
  }

  return SetVirtualFormatImpl(parameters.Format);
}

}  // namespace ProxyAudio
