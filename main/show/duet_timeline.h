// 双机演出层：时间轴加载与推进
// 只做"读表 + 判断到点"，不碰音频、不碰舵机、不碰屏幕。

#ifndef SHOW_DUET_TIMELINE_H_
#define SHOW_DUET_TIMELINE_H_

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "show/duet_cue.h"

namespace show {

class DuetTimeline {
 public:
  DuetTimeline() = default;
  DuetTimeline(const DuetTimeline&) = delete;
  DuetTimeline& operator=(const DuetTimeline&) = delete;

  // 从 assets 分区加载 json 时间轴。资源不存在或格式错误返回非 ESP_OK。
  esp_err_t LoadFromAssets(const char* asset_name);

  // 从内存中的 json 文本加载。单元测试与离线验证用。
  esp_err_t LoadFromJson(const char* json, size_t len);

  // 直接填充，供静态表或测试使用。cues 必须按 t_ms 升序。
  esp_err_t SetCues(const Cue* cues, size_t count);

  const Cue* cues() const { return cues_; }
  size_t count() const { return count_; }

  // 最后一条 cue 的时刻，用于判断演出是否该收尾。
  uint32_t last_cue_ms() const {
    return count_ == 0 ? 0 : cues_[count_ - 1].t_ms;
  }

  // 音频与动作之间的固定补偿量，单位毫秒。
  // 正数表示动作比音频提早，由实测校准后写入 json 的 calib_offset_ms。
  uint16_t calib_offset_ms() const { return calib_offset_ms_; }

 private:
  Cue cues_[kMaxCues];
  size_t count_ = 0;
  uint16_t calib_offset_ms_ = 0;

  void Reset();
};

}  // namespace show

#endif  // SHOW_DUET_TIMELINE_H_
