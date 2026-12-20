#pragma once

#include <stdint.h>

enum class StoryAudioPhase { Idle, Buffering, Playing, Failed };
enum class StoryAudioEvent { None, Started, Complete, StartTimeout, Stalled, Stopped };

uint32_t storyPcmChunks();

struct StoryAudioState {
  static constexpr uint32_t START_TIMEOUT_MS = 20000;
  static constexpr uint32_t STALL_TIMEOUT_MS = 15000;
  // The library can deliver its queued EOF event on the next loop after stopping.
  static constexpr uint32_t STOP_GRACE_MS = 400;

  StoryAudioPhase phase = StoryAudioPhase::Idle;

  void begin(uint32_t now, uint32_t chunks) {
    phase = StoryAudioPhase::Buffering;
    startedAt = lastPcmAt = now;
    lastChunks = chunks;
    stopped = false;
  }

  StoryAudioEvent poll(uint32_t now, uint32_t chunks, bool running, bool eof) {
    if (phase != StoryAudioPhase::Buffering && phase != StoryAudioPhase::Playing) {
      return StoryAudioEvent::None;
    }
    const bool newPcm = chunks != lastChunks;
    const bool justStarted = newPcm && phase == StoryAudioPhase::Buffering;
    if (newPcm) {
      lastChunks = chunks;
      lastPcmAt = now;
      phase = StoryAudioPhase::Playing;
    }
    // AudioI2S also emits EOF for certain startup errors; require actual PCM.
    if (eof) return phase == StoryAudioPhase::Playing
                       ? StoryAudioEvent::Complete : StoryAudioEvent::Stopped;

    if (running) {
      stopped = false;
    } else if (!stopped) {
      stopped = true;
      stoppedAt = now;
    } else if (now - stoppedAt >= STOP_GRACE_MS) {
      return StoryAudioEvent::Stopped;
    }

    if (phase == StoryAudioPhase::Buffering && now - startedAt >= START_TIMEOUT_MS) {
      return StoryAudioEvent::StartTimeout;
    }
    if (phase == StoryAudioPhase::Playing && now - lastPcmAt >= STALL_TIMEOUT_MS) {
      return StoryAudioEvent::Stalled;
    }
    return justStarted ? StoryAudioEvent::Started : StoryAudioEvent::None;
  }

 private:
  uint32_t startedAt = 0, lastPcmAt = 0, stoppedAt = 0, lastChunks = 0;
  bool stopped = false;
};
