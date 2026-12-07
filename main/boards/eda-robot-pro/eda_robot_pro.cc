#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "show/duet_player.h"

#include <esp_timer.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstring>
#include <memory>

#include "assets.h"

#include <wifi_station.h>
#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>

#define TAG "EDARobotPro"

extern void InitializeEDARobotDogController();
extern bool EDARobotDogExecuteShowGait(int gait_id, uint16_t duration_ms);

// --- 双机演出：板级装配 -----------------------------------------------------
// 演出层只做时间推进，所有硬件动作由这里的回调落地。

namespace {

// 上电到开演的等待时间已取消，改为 key2 短按触发。
// 原因：上电自动演戏会在烧录验证阶段就驱动舵机，既干扰调试也可能掉电。

uint32_t DuetNowMs() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// 音频任务的提前推送量。队列深度为 40 包 × 60 ms，这里只提前推 500 ms，
// 既能保证不断音，又能让中止延迟控制在半秒内。需按实际听感调整。
constexpr uint32_t kAudioLeadMs = 500;

// 音频代际。每次停声递增，任务发现自己的代际过期就主动退出。
// 用代际而不是布尔标志，避免旧任务在标志被重置后重新"复活"。
volatile uint32_t s_audio_generation = 0;

// 把 ogg 拆成 opus 包逐包推送，每推一包检查一次中止标志。
// 与 AudioService::PlaySound 的区别就在这里：PlaySound 一旦开始必须推完整段，
// 无法中断，因此无法实现"切回 AI 模式立即停声"。
void StreamOggInterruptibly(const uint8_t* buf, size_t size, uint32_t gen) {
  AudioService& audio = Application::GetInstance().GetAudioService();
  const uint32_t start_ms = DuetNowMs();
  size_t offset = 0;
  bool seen_head = false;
  bool seen_tags = false;
  int sample_rate = 16000;
  uint32_t packet_index = 0;

  while (offset + 27 <= size) {
    if (gen != s_audio_generation) {
      return;
    }
    // 定位下一个 OggS 页头
    size_t pos = offset;
    while (pos + 4 <= size && !(buf[pos] == 'O' && buf[pos + 1] == 'g' &&
                                buf[pos + 2] == 'g' && buf[pos + 3] == 'S')) {
      pos += 1;
    }
    if (pos + 27 > size) {
      return;
    }
    const uint8_t* page = buf + pos;
    const uint8_t page_segments = page[26];
    const size_t seg_table = pos + 27;
    if (seg_table + page_segments > size) {
      return;
    }
    size_t body_size = 0;
    for (size_t i = 0; i < page_segments; ++i) {
      body_size += page[27 + i];
    }
    const size_t body = seg_table + page_segments;
    if (body + body_size > size) {
      return;
    }

    size_t cur = body;
    size_t seg = 0;
    while (seg < page_segments) {
      size_t packet_len = 0;
      const size_t packet_start = cur;
      bool continued = false;
      do {
        const uint8_t lacing = page[27 + seg];
        seg += 1;
        packet_len += lacing;
        cur += lacing;
        continued = (lacing == 255);
      } while (continued && seg < page_segments);

      if (packet_len == 0) {
        continue;
      }
      const uint8_t* packet_ptr = buf + packet_start;

      if (!seen_head) {
        if (packet_len >= 19 &&
            std::memcmp(packet_ptr, "OpusHead", 8) == 0) {
          seen_head = true;
          if (packet_len >= 16) {
            sample_rate = packet_ptr[12] | (packet_ptr[13] << 8) |
                          (packet_ptr[14] << 16) | (packet_ptr[15] << 24);
          }
        }
        continue;
      }
      if (!seen_tags) {
        if (packet_len >= 8 && std::memcmp(packet_ptr, "OpusTags", 8) == 0) {
          seen_tags = true;
        }
        continue;
      }

      // 节流：让推送进度跟随时间轴，每包固定 60 ms
      const uint32_t target_ms = packet_index * 60;
      while (gen == s_audio_generation &&
             (DuetNowMs() - start_ms) + kAudioLeadMs < target_ms) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      if (gen != s_audio_generation) {
        return;
      }

      // 队列满时重试：move 之后原对象不可用，所以每次重建
      bool pushed = false;
      while (gen == s_audio_generation && !pushed) {
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = sample_rate;
        packet->frame_duration = 60;
        packet->payload.assign(packet_ptr, packet_ptr + packet_len);
        pushed = audio.PushPacketToDecodeQueue(std::move(packet), false);
        if (!pushed) {
          vTaskDelay(pdMS_TO_TICKS(10));
        }
      }
      if (gen != s_audio_generation) {
        return;
      }
      packet_index += 1;
    }
    offset = body + body_size;
  }
}

// 立即停声：递增代际让音频任务自行退出，再清空解码队列，
// 否则队列里已入队的包还会继续响一两秒。
void StopDuetAudio() {
  s_audio_generation += 1;
  Application::GetInstance().GetAudioService().ResetDecoder();
}

// 整段音轨播放任务。栈 8192 为初值，需用 uxTaskGetStackHighWaterMark 实测。
void DuetAudioTask(void* arg) {
  const uint32_t gen = s_audio_generation;
  void* data = nullptr;
  size_t size = 0;
  if (!Assets::GetInstance().GetAssetData("duet_full.ogg", data, size)) {
    ESP_LOGE(TAG, "assets 中找不到 duet_full.ogg");
    show::DuetPlayer::Instance().NotifyAudioStarted(DuetNowMs());
    vTaskDelete(nullptr);
    return;
  }
  show::DuetPlayer::Instance().NotifyAudioStarted(DuetNowMs());
  StreamOggInterruptibly(static_cast<const uint8_t*>(data), size, gen);
  ESP_LOGI(TAG, "音轨任务结束");
  vTaskDelete(nullptr);
}

// 演出初始化 + 心跳。
// 必须放在独立任务里：板级构造函数跑在 app_main 任务上，默认栈只有
// 数 KB，在其中解析 2.6 KB 的 JSON 会把栈撑爆并导致重启循环。
void DuetTask(void* arg) {
  show::DuetPlayer& player = show::DuetPlayer::Instance();
  esp_err_t err = player.Load("show_duet_a.json");
  if (err != ESP_OK) {
    err = player.Load("show_duet_b.json");
  }
  if (err != ESP_OK) {
    ESP_LOGI(TAG, "未找到演出时间轴，本次不演出");
    vTaskDelete(nullptr);
    return;
  }
  ESP_LOGI(TAG, "演出层就绪，按 key2 短按开演");
  while (true) {
    player.Tick(DuetNowMs());
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

const char* DuetEmoteName(show::EmoteId id) {
  switch (id) {
    case show::EmoteId::kHappy:
      return "happy";
    case show::EmoteId::kSad:
      return "sad";
    case show::EmoteId::kAngry:
      return "angry";
    case show::EmoteId::kSurprised:
      return "surprised";
    case show::EmoteId::kConfused:
      return "confused";
    case show::EmoteId::kSleepy:
      return "sleepy";
    case show::EmoteId::kConfident:
      return "confident";
    default:
      return "neutral";
  }
}

}  // namespace

// 甲狗烧 a 包（含音轨），乙狗烧 b 包（只有动作），固件完全相同。
void InitializeDuetShow() {
  show::DuetPlayer& player = show::DuetPlayer::Instance();
  player.SetHandlers(
      [](show::GaitId id, uint16_t duration_ms) {
        EDARobotDogExecuteShowGait(static_cast<int>(id), duration_ms);
      },
      [](show::EmoteId id) {
        Display* display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
          display->SetEmotion(DuetEmoteName(id));
        }
      },
      [](uint8_t audio_index) {
        (void)audio_index;
        // 从头播放：先让上一段退出并清空队列，再重新起一个任务
        StopDuetAudio();
        xTaskCreate(DuetAudioTask, "duet_audio", 8192, nullptr, 3, nullptr);
      });

  // 栈 6144：cJSON 解析与日志格式化都在这个任务里完成，需实测收敛
  xTaskCreate(DuetTask, "duet_show", 6144, nullptr, 5, nullptr);
}

// 由 key2 短按触发开演。两台各按一次，误差取决于按压时刻。
// 只置请求标志，真正启动在演出任务里执行，避免跨任务改写状态。
void StartDuetShow() {
  show::DuetPlayer::Instance().RequestStart();
}

class EDARobotPro : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button key2_button_;
    // false = AI 模式（默认），true = 相声模式
    bool show_mode_ = false;

    // 切换 AI 模式 / 相声模式。相声模式下屏幕只显示放大的表情。
    void ToggleShowMode() {
        show_mode_ = !show_mode_;
        Application& app = Application::GetInstance();
        AudioService& audio = app.GetAudioService();

        if (show_mode_) {
            // 进相声模式：先掐断 AI 的输入输出，避免抢麦、误唤醒与混音
            app.AbortSpeaking(kAbortReasonNone);
            app.StopListening();
            audio.EnableWakeWordDetection(false);
            audio.EnableVoiceProcessing(false);
            // 清掉可能还挂在队列里的 AI 语音包
            audio.ResetDecoder();
            if (display_ != nullptr) {
                display_->SetShowMode(true);
            }
            ESP_LOGI(TAG, "切换到相声模式（AI 唤醒已关闭）");
            StartDuetShow();
        } else {
            // 回 AI 模式：先停演出音频，再恢复语音链路。
            // 注意顺序：EnableVoiceProcessing(true) 内部会 ResetDecoder，
            // 必须在演出音频停止之后调用。
            show::DuetPlayer::Instance().RequestStop();
            StopDuetAudio();
            audio.EnableVoiceProcessing(true);
            audio.EnableWakeWordDetection(true);
            if (display_ != nullptr) {
                display_->SetShowMode(false);
            }
            ESP_LOGI(TAG, "切换到 AI 模式（唤醒已恢复）");
            // 退出演出后归中位，免得停在跪姿或趴姿上
            EDARobotDogExecuteShowGait(static_cast<int>(show::GaitId::kHome),
                                      1000);
        }
    }
    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
        ESP_LOGI(TAG, "SSD1306 driver installed");

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }


    // EDA机器狗控制器初始化
    void InitializeEDARobotDogController() {
        ESP_LOGI(TAG, "初始化EDA机器狗MCP控制器");
        ::InitializeEDARobotDogController();
    }
void InitializeButtons() {

        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        // 长按 key2 满 3 秒：写入 force_ap 然后重启，开机直接进 AP 配网
        key2_button_.OnLongPress([this]() {
            ESP_LOGW(TAG, "key2 长按 3 秒，进入配网模式");
            ResetWifiConfiguration();
        });

        // 短按 key2：AI 模式 / 相声模式 切换
        key2_button_.OnClick([this]() { ToggleShowMode(); });

    }

public:
    EDARobotPro() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        key2_button_(KEY2_BUTTON_GPIO, false, 3000) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeEDARobotDogController();
        InitializeButtons();
        InitializeDuetShow();
    }



    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(EDARobotPro);