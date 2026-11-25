// 双机演出层：时间轴指令定义
// 纯数据与枚举，不依赖任何硬件，可在 PC 上单独编译测试。

#ifndef SHOW_DUET_CUE_H_
#define SHOW_DUET_CUE_H_

#include <cstddef>
#include <cstdint>

namespace show {

// 时间轴上一条指令的类型。
enum class CueType : uint8_t {
  kSay = 0,    // 播报一段音频（id = 音频资源序号）
  kGait = 1,   // 执行一个步态动作（id = GaitId，param = 动作时长 ms）
  kEmote = 2,  // 切换 OLED 表情（id = 表情编号）
  kWait = 3,   // 空等（param = 等待时长 ms），用于制造停顿
};

// 步态动作编号，与 EDARobotDog 的公开能力一一对应。
// 顺序一旦发布不得重排，json 里用字符串名引用，不依赖序号。
enum class GaitId : uint8_t {
  kHome = 0,
  kWalkForward = 1,
  kWalkBackward = 2,
  kTurnLeft = 3,
  kTurnRight = 4,
  kSit = 5,
  kStand = 6,
  kStretch = 7,
  kShake = 8,
  kLieDown = 9,
  kKneel = 10,
  kLiftLeftFront = 11,
  kLiftLeftRear = 12,
  kLiftRightFront = 13,
  kLiftRightRear = 14,
  kSleep = 15,
};

// OLED 表情编号。名字必须与 font_awesome.c 中的符号表完全一致，
// 否则 OledDisplay::SetEmotion 会退回中性脸。
enum class EmoteId : uint8_t {
  kNeutral = 0,
  kHappy = 1,
  kSad = 2,
  kAngry = 3,
  kSurprised = 4,
  kConfused = 5,
  kSleepy = 6,
  kConfident = 7,
};

struct Cue {
  uint32_t t_ms;   // 相对演出起点的时刻，单位毫秒
  CueType type;    // 指令类型
  uint8_t id;      // GaitId / EmoteId / 音频序号
  uint16_t param;  // 动作时长或等待时长，单位毫秒；不适用时为 0
};

// 时间轴容量上限。静态数组，避免运动热路径上的动态分配。
constexpr size_t kMaxCues = 256;

// 动作时长下限与上限，单位毫秒。
// 与 eda_dog_controller.cc 中 MCP 工具的 speed 取值范围保持一致。
constexpr uint16_t kMinActionMs = 500;
constexpr uint16_t kMaxActionMs = 3000;

// 单条动作默认时长，单位毫秒。仅作缺省值，实际值必须实测后写入 json。
constexpr uint16_t kDefaultActionMs = 1000;

// 把任意输入夹到安全动作时长区间，防止堵转或动作被压缩到失真。
constexpr uint16_t ClampActionMs(uint32_t value) {
  return value < kMinActionMs
             ? kMinActionMs
             : (value > kMaxActionMs ? kMaxActionMs
                                     : static_cast<uint16_t>(value));
}

}  // namespace show

#endif  // SHOW_DUET_CUE_H_
