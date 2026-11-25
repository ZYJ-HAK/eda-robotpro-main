// 双机演出层：时间轴加载与推进（实现）
// 依赖：cJSON、assets 分区。不依赖舵机与音频服务。

#include "show/duet_timeline.h"

#include <cstring>

#include <cJSON.h>
#include <esp_log.h>

#include "assets.h"

namespace show {
namespace {

constexpr char kTag[] = "DuetTimeline";

struct GaitNameEntry {
  const char* name;
  GaitId id;
};

// json 里的动作名。同学改时间轴时只认这些字符串。
constexpr GaitNameEntry kGaitNames[] = {
    {"home", GaitId::kHome},
    {"walk_forward", GaitId::kWalkForward},
    {"walk_backward", GaitId::kWalkBackward},
    {"turn_left", GaitId::kTurnLeft},
    {"turn_right", GaitId::kTurnRight},
    {"sit", GaitId::kSit},
    {"stand", GaitId::kStand},
    {"stretch", GaitId::kStretch},
    {"shake", GaitId::kShake},
    {"lie_down", GaitId::kLieDown},
    {"kneel", GaitId::kKneel},
    {"lift_left_front", GaitId::kLiftLeftFront},
    {"lift_left_rear", GaitId::kLiftLeftRear},
    {"lift_right_front", GaitId::kLiftRightFront},
    {"lift_right_rear", GaitId::kLiftRightRear},
    {"sleep", GaitId::kSleep},
};

struct EmoteNameEntry {
  const char* name;
  EmoteId id;
};

// 表情名必须与 font_awesome.c 的符号表一致
constexpr EmoteNameEntry kEmoteNames[] = {
    {"neutral", EmoteId::kNeutral}, {"happy", EmoteId::kHappy},
    {"sad", EmoteId::kSad},         {"angry", EmoteId::kAngry},
    {"surprised", EmoteId::kSurprised}, {"confused", EmoteId::kConfused},
    {"sleepy", EmoteId::kSleepy},   {"confident", EmoteId::kConfident},
};

bool LookupGait(const char* name, GaitId* out) {
  if (name == nullptr || out == nullptr) {
    return false;
  }
  for (const auto& entry : kGaitNames) {
    if (std::strcmp(entry.name, name) == 0) {
      *out = entry.id;
      return true;
    }
  }
  return false;
}

bool LookupEmote(const char* name, EmoteId* out) {
  if (name == nullptr || out == nullptr) {
    return false;
  }
  for (const auto& entry : kEmoteNames) {
    if (std::strcmp(entry.name, name) == 0) {
      *out = entry.id;
      return true;
    }
  }
  return false;
}

// 解析单条 cue。无法识别时返回 false，由调用方跳过并计数。
bool ParseCue(const cJSON* item, Cue* out) {
  if (item == nullptr || out == nullptr) {
    return false;
  }
  const cJSON* t = cJSON_GetObjectItemCaseSensitive(item, "t");
  const cJSON* type = cJSON_GetObjectItemCaseSensitive(item, "type");
  if (!cJSON_IsNumber(t) || !cJSON_IsString(type)) {
    return false;
  }
  out->t_ms = static_cast<uint32_t>(t->valuedouble);
  out->id = 0;
  out->param = 0;

  const char* type_name = type->valuestring;
  const cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "id");
  const cJSON* param = cJSON_GetObjectItemCaseSensitive(item, "param");

  if (std::strcmp(type_name, "say") == 0) {
    if (!cJSON_IsNumber(id)) {
      return false;
    }
    out->type = CueType::kSay;
    out->id = static_cast<uint8_t>(id->valueint);
    return true;
  }
  if (std::strcmp(type_name, "gait") == 0) {
    GaitId gait = GaitId::kHome;
    if (!LookupGait(cJSON_IsString(id) ? id->valuestring : nullptr, &gait)) {
      return false;
    }
    out->type = CueType::kGait;
    out->id = static_cast<uint8_t>(gait);
    out->param = cJSON_IsNumber(param)
                     ? ClampActionMs(static_cast<uint32_t>(param->valueint))
                     : kDefaultActionMs;
    return true;
  }
  if (std::strcmp(type_name, "emote") == 0) {
    EmoteId emote = EmoteId::kNeutral;
    if (!LookupEmote(cJSON_IsString(id) ? id->valuestring : nullptr, &emote)) {
      return false;
    }
    out->type = CueType::kEmote;
    out->id = static_cast<uint8_t>(emote);
    return true;
  }
  if (std::strcmp(type_name, "wait") == 0) {
    out->type = CueType::kWait;
    out->param = cJSON_IsNumber(param)
                     ? static_cast<uint16_t>(param->valueint)
                     : kDefaultActionMs;
    return true;
  }
  return false;
}

}  // namespace

void DuetTimeline::Reset() {
  count_ = 0;
  calib_offset_ms_ = 0;
}

esp_err_t DuetTimeline::LoadFromAssets(const char* asset_name) {
  if (asset_name == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  void* ptr = nullptr;
  size_t size = 0;
  if (!Assets::GetInstance().GetAssetData(asset_name, ptr, size) ||
      ptr == nullptr || size == 0) {
    ESP_LOGW(kTag, "assets 中找不到时间轴: %s", asset_name);
    return ESP_ERR_NOT_FOUND;
  }
  return LoadFromJson(static_cast<const char*>(ptr), size);
}

esp_err_t DuetTimeline::LoadFromJson(const char* json, size_t len) {
  if (json == nullptr || len == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  Reset();

  cJSON* root = cJSON_ParseWithLength(json, len);
  if (root == nullptr) {
    ESP_LOGE(kTag, "时间轴 json 解析失败");
    return ESP_ERR_INVALID_RESPONSE;
  }

  esp_err_t err = ESP_OK;
  const cJSON* calib = cJSON_GetObjectItemCaseSensitive(root, "calib_offset_ms");
  if (cJSON_IsNumber(calib) && calib->valueint > 0) {
    calib_offset_ms_ = static_cast<uint16_t>(calib->valueint);
  }

  const cJSON* cues = cJSON_GetObjectItemCaseSensitive(root, "cues");
  if (!cJSON_IsArray(cues)) {
    cJSON_Delete(root);
    return ESP_ERR_INVALID_RESPONSE;
  }

  size_t skipped = 0;
  const cJSON* item = nullptr;
  cJSON_ArrayForEach(item, cues) {
    if (count_ >= kMaxCues) {
      skipped += 1;
      continue;
    }
    Cue cue = {};
    if (!ParseCue(item, &cue)) {
      skipped += 1;
      continue;
    }
    // 保证升序：若发现乱序则就地丢弃，避免运行期动作倒放
    if (count_ > 0 && cue.t_ms < cues_[count_ - 1].t_ms) {
      ESP_LOGW(kTag, "cue 乱序已丢弃: t=%u", cue.t_ms);
      skipped += 1;
      continue;
    }
    cues_[count_] = cue;
    count_ += 1;
  }

  if (skipped > 0) {
    ESP_LOGW(kTag, "共跳过 %u 条无效 cue", static_cast<unsigned>(skipped));
  }
  if (count_ == 0) {
    err = ESP_ERR_INVALID_RESPONSE;
  } else {
    ESP_LOGI(kTag, "时间轴加载完成: %u 条, 末条 t=%u ms",
             static_cast<unsigned>(count_), last_cue_ms());
  }
  cJSON_Delete(root);
  return err;
}

esp_err_t DuetTimeline::SetCues(const Cue* cues, size_t count) {
  if (cues == nullptr || count == 0 || count > kMaxCues) {
    return ESP_ERR_INVALID_ARG;
  }
  for (size_t i = 1; i < count; ++i) {
    if (cues[i].t_ms < cues[i - 1].t_ms) {
      return ESP_ERR_INVALID_ARG;
    }
  }
  Reset();
  for (size_t i = 0; i < count; ++i) {
    cues_[i] = cues[i];
  }
  count_ = count;
  return ESP_OK;
}

}  // namespace show
