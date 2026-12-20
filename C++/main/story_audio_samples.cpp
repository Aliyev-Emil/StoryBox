#include "story_audio_state.h"
#include <atomic>

namespace {
std::atomic<uint32_t> pcmChunks{0};
}

// Keep this definition in its own file, without Audio.h's weak declaration.
// It observes PCM being passed to the output buffer; it does not modify it.
void audio_process_raw_samples(int32_t*, int16_t validSamples) {
  if (validSamples > 0) pcmChunks.fetch_add(1, std::memory_order_relaxed);
}

uint32_t storyPcmChunks() {
  return pcmChunks.load(std::memory_order_relaxed);
}
