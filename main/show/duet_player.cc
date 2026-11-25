// 双机演出层：播放器（实现）
// 关键约束：Tick 绝不阻塞、绝不做硬件调用、绝不动态分配。

#include "show/duet_player.h"

#include <esp_log.h>

namespace show {
namespace {

constexpr char kTag[] = "DuetPlayer";

}  // namespace

DuetPlayer& DuetPlayer::Instance() {
  static DuetPlayer instance;
  return instance;
}

void DuetPlayer::SetHandlers(GaitHandler gait, EmoteHandler emote,
                             SayHandler say) {
  gait_handler_ = std::move(gait);
  emote_handler_ = std::move(emote);
  say_handler_ = std::move(say);
}

esp_err_t DuetPlayer::Load(const char* asset_name) {
  return timeline_.LoadFromAssets(asset_name);
}

bool DuetPlayer::HasAudioCue() const {
  for (size_t i = 0; i < timeline_.count(); ++i) {
    if (timeline_.cues()[i].type == CueType::kSay) {
      return true;
    }
  }
  return false;
}

void DuetPlayer::RequestStart() { start_requested_ = true; }

void DuetPlayer::RequestStop() { stop_requested_ = true; }

esp_err_t DuetPlayer::Start(uint32_t now_ms) {
  if (timeline_.count() == 0) {
    ESP_LOGW(kTag, "时间轴为空，拒绝起跑");
    return ESP_ERR_INVALID_STATE;
  }

  cursor_ = 0;
  last_gait_end_ms_ = 0;
  origin_ms_ = now_ms;
  start_call_ms_ = now_ms;

  if (HasAudioCue()) {
    // 有音频的机器等"真正出声"那一刻再对齐，避免解码缓冲造成整体偏移。
    state_ = State::kWaitingAudio;
    // 先把首条 say 放行，否则等待期间 Tick 不派发任何指令，音频永远起不来。
    if (timeline_.cues()[0].type == CueType::kSay) {
      Dispatch(timeline_.cues()[0]);
      cursor_ = 1;
    }
    ESP_LOGI(kTag, "等待音频链路就绪后起跑");
  } else {
    // 哑巴捧哏没有音频，直接以本次调用为时间零点
    Begin(now_ms);
  }
  return ESP_OK;
}

void DuetPlayer::NotifyAudioStarted(uint32_t now_ms) {
  if (state_ != State::kWaitingAudio) {
    return;
  }
  ESP_LOGI(kTag, "音频已起播，演出对齐");
  Begin(now_ms);
}

void DuetPlayer::Begin(uint32_t now_ms) {
  origin_ms_ = now_ms;
  // 不重置 cursor_：Start 可能已放行过 t=0 的指令，重置会导致重复派发。
  state_ = State::kRunning;
  ESP_LOGI(kTag, "演出开始，共 %u 条 cue",
           static_cast<unsigned>(timeline_.count()));
}

void DuetPlayer::Stop() {
  if (state_ != State::kIdle) {
    ESP_LOGW(kTag, "演出停止于第 %u 条", static_cast<unsigned>(cursor_));
  }
  state_ = State::kIdle;
  cursor_ = 0;
}

void DuetPlayer::Tick(uint32_t now_ms) {
  // 先把外部请求消化掉，保证状态变更只发生在当前任务里
  if (start_requested_) {
    start_requested_ = false;
    Start(now_ms);
  }
  if (stop_requested_) {
    stop_requested_ = false;
    if (state_ != State::kIdle) {
      Stop();
    }
  }

  if (state_ == State::kWaitingAudio) {
    if (now_ms - start_call_ms_ >= kAudioStartTimeoutMs) {
      ESP_LOGW(kTag, "音频起播超时，按下令时刻起跑");
      Begin(start_call_ms_);
    }
    return;
  }
  if (state_ != State::kRunning) {
    return;
  }

  const uint32_t show_ms = now_ms - origin_ms_;
  const uint32_t ahead_ms = show_ms + timeline_.calib_offset_ms();

  while (cursor_ < timeline_.count()) {
    const Cue& cue = timeline_.cues()[cursor_];
    if (cue.t_ms > ahead_ms) {
      break;
    }

    // 落后过多时主动丢弃过期的动作，只保表情与音频。
    // 否则动作队列会越积越晚，最终整段脱节。
    const bool too_late = (ahead_ms - cue.t_ms) > kMaxLagMs;
    if (cue.type == CueType::kGait) {
      // 上一个动作尚未结束时不再压入新动作，避免舵机队列堵塞。
      const bool overlapping = cue.t_ms < last_gait_end_ms_;
      if (too_late || overlapping) {
        ESP_LOGW(kTag, "丢弃动作 cue t=%u（滞后或重叠）", cue.t_ms);
        cursor_ += 1;
        continue;
      }
    }

    Dispatch(cue);
    cursor_ += 1;
  }

  if (cursor_ >= timeline_.count() &&
      show_ms > timeline_.last_cue_ms() + kMaxLagMs) {
    ESP_LOGI(kTag, "演出结束");
    state_ = State::kIdle;
  }
}

void DuetPlayer::Dispatch(const Cue& cue) {
  switch (cue.type) {
    case CueType::kSay:
      if (say_handler_) {
        say_handler_(cue.id);
      }
      break;
    case CueType::kGait:
      last_gait_end_ms_ = cue.t_ms + cue.param;
      if (gait_handler_) {
        gait_handler_(static_cast<GaitId>(cue.id), cue.param);
      }
      break;
    case CueType::kEmote:
      if (emote_handler_) {
        emote_handler_(static_cast<EmoteId>(cue.id));
      }
      break;
    case CueType::kWait:
      // 空等仅用于在时间轴上占位，无需动作。
      break;
  }
}

}  // namespace show
