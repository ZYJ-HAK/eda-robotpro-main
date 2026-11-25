// 双机演出层：播放器
// 负责按时间轴派发指令。非阻塞，由主循环 Tick 驱动。
// 不直接调用任何硬件接口，动作/表情/音频全部通过回调交给板级实现。

#ifndef SHOW_DUET_PLAYER_H_
#define SHOW_DUET_PLAYER_H_

#include <cstdint>
#include <functional>

#include "esp_err.h"
#include "show/duet_cue.h"
#include "show/duet_timeline.h"

namespace show {

// 音频真正开始出声后，最多等这么久仍无通知，就自行起跑。
// 乙狗没有音频 cue，不会走这条等待路径。
constexpr uint32_t kAudioStartTimeoutMs = 5000;

// 允许的最大落后量。落后超过该值时跳过中间的动作 cue，
// 只保留最新一条，避免动作队列越积越晚导致整段脱节。
// 取值需实测校准，过小会丢动作，过大会积压。
constexpr uint32_t kMaxLagMs = 3000;

class DuetPlayer {
 public:
  using GaitHandler = std::function<void(GaitId id, uint16_t duration_ms)>;
  using EmoteHandler = std::function<void(EmoteId id)>;
  using SayHandler = std::function<void(uint8_t audio_index)>;

  static DuetPlayer& Instance();

  // 注入板级实现。未注入时一切指令为空操作，便于 PC 端只验时序。
  void SetHandlers(GaitHandler gait, EmoteHandler emote, SayHandler say);

  // 从 assets 加载时间轴。
  esp_err_t Load(const char* asset_name);

  // 开始演出。now_ms 为调用方的单调毫秒时基。
  esp_err_t Start(uint32_t now_ms);

  // 音频链路真正开始播放时调用，用于把时间零点对齐到"出声"而非"下令"。
  void NotifyAudioStarted(uint32_t now_ms);

  // 由按键等外部任务调用。真正执行发生在 Tick 所在任务里，
  // 避免两个任务同时改写游标与状态。
  void RequestStart();
  void RequestStop();

  // 由主循环周期调用，建议周期不超过 20 ms。非阻塞。
  void Tick(uint32_t now_ms);

  // 立即停止：清状态，不再派发任何指令。不负责归中位，那由板级 done。
  void Stop();

  bool running() const { return state_ == State::kRunning; }
  size_t dispatched() const { return cursor_; }
  size_t total() const { return timeline_.count(); }

 private:
  enum class State : uint8_t { kIdle = 0, kWaitingAudio = 1, kRunning = 2 };

  DuetPlayer() = default;
  DuetPlayer(const DuetPlayer&) = delete;
  DuetPlayer& operator=(const DuetPlayer&) = delete;

  void Begin(uint32_t now_ms);
  void Dispatch(const Cue& cue);
  bool HasAudioCue() const;

  DuetTimeline timeline_;
  GaitHandler gait_handler_;
  EmoteHandler emote_handler_;
  SayHandler say_handler_;

  State state_ = State::kIdle;
  uint32_t origin_ms_ = 0;       // 演出时间零点
  uint32_t start_call_ms_ = 0;   // Start 被调用的时刻，用于超时判断
  size_t cursor_ = 0;            // 下一条待派发的 cue 下标
  uint32_t last_gait_end_ms_ = 0;  // 上一个动作预计结束时刻

  // 跨任务请求标志。单写单读，bool 赋值本身是原子的，
  // 真正的状态变更统一在 Tick 里做。
  volatile bool start_requested_ = false;
  volatile bool stop_requested_ = false;
};

}  // namespace show

#endif  // SHOW_DUET_PLAYER_H_
