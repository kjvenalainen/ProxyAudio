// Copyright (c) 2026 Tap Turtle
// See LICENSE for license details.

#include "Dispatch.hpp"

namespace ProxyAudio {

void DispatchAsync(dispatch_queue_t queue, dispatch_block_t block) {
  dispatch_async(queue, block);
}

void DispatchAsync(dispatch_block_t block) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), block);
}

void DispatchAfter(dispatch_block_t block, const DispatchTime& time) {
  dispatch_after(time.Get(), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                 block);
}

}  // namespace ProxyAudio
