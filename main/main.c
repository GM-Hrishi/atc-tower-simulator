#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <math.h>
#include <stdio.h>
#include <string.h>


#include "driver/uart.h"
#include "es8311.h"
#include "esp_rom_sys.h"


/* ---- WiFi/Web/ATC headers ---- */
#include "audio_relay.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "tower_state.h"
#include "web_server.h"
#include "wifi_ap.h"


static const char *TAG = "APP";

/* ---------- Display pins ---------- */
#define PIN_CS 20
#define PIN_RST 21
#define PIN_DC 22
#define PIN_MOSI 23
#define PIN_SCK 26
#define PIN_MISO 27
#define LCD_W 240
#define LCD_H 320

/* ---------- I2C / I2S pins ---------- */
#define I2C_SCL 8
#define I2C_SDA 7
#define I2S_MCLK 13
#define I2S_BCLK 12
#define I2S_WS 10
#define I2S_DIN 11
#define I2S_DOUT 9
#define TOWER_PTT_BUTTON_GPIO 32 // RESERVED — not yet wired, physical button pass pending.
#define SAMPLE_RATE 16000
#define PRE_EMPHASIS_ALPHA 0.95f  /* Range 0.0 (none) to 0.95 (max brightness). 0.80 provides a solid high-pass/brightening effect for speech. */

/* ---------- EQ params ---------- */
#define NUM_BARS 48
#define SAMPLES_PER_BAR 16
#define BUF_SAMPLES (NUM_BARS * SAMPLES_PER_BAR)
#define NOISE_FLOOR 1200.0f
#define MAX_RANGE 9000.0f

static i2s_chan_handle_t rx_handle;
static es8311_handle_t es_handle;
static esp_lcd_panel_handle_t panel_handle;
static esp_lcd_panel_io_handle_t io_handle;

typedef enum { STATE_HOME } app_state_t;
static app_state_t state = STATE_HOME;

/* ====================== LCD ====================== */
static void lcd_fill_rect(int x, int y, int w, int h, uint16_t color) {
  if (w <= 0 || h <= 0) return;
  static uint16_t line[LCD_W];
  for (int i = 0; i < w; i++) line[i] = color;
  for (int row = 0; row < h; row++) {
      esp_err_t err = esp_lcd_panel_draw_bitmap(panel_handle, x, y + row, x + w, y + row + 1, line);
      if (err != ESP_OK) ESP_LOGI(TAG, "[TRACE] esp_lcd_panel_draw_bitmap returned %s", esp_err_to_name(err));
  }
}

static void lcd_init(void) {
  spi_bus_config_t buscfg = {
      .mosi_io_num = PIN_MOSI,
      .miso_io_num = PIN_MISO,
      .sclk_io_num = PIN_SCK,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
      .max_transfer_sz = LCD_W * 80 * 2,
  };
  ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));

  esp_lcd_panel_io_spi_config_t io_config = {
      .cs_gpio_num = PIN_CS,
      .dc_gpio_num = PIN_DC,
      .spi_mode = 0,
      .pclk_hz = 5 * 1000 * 1000,
      .trans_queue_depth = 10,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
  };
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io_handle));

  esp_lcd_panel_dev_config_t panel_config = {
      .reset_gpio_num = PIN_RST,
      .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
      .bits_per_pixel = 16,
  };
  esp_err_t err_panel =
      esp_lcd_new_panel_ili9341(io_handle, &panel_config, &panel_handle);
  ESP_ERROR_CHECK(err_panel);
  ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
  vTaskDelay(pdMS_TO_TICKS(100));
  ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
  vTaskDelay(pdMS_TO_TICKS(100));
  ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
  ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));
  ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, false,
                                       true)); // fix vertical flip only
  ESP_LOGI(TAG, "Display initialized");
}

/* ====================== Tiny 5x7 font (A-Z + space + digits + dot)
 * ====================== */
static const uint8_t font5x7[26][5] = {
    /*A*/ {0x7E, 0x11, 0x11, 0x11, 0x7E},
    /*B*/ {0x7F, 0x49, 0x49, 0x49, 0x36},
    /*C*/ {0x3E, 0x41, 0x41, 0x41, 0x22},
    /*D*/ {0x7F, 0x41, 0x41, 0x22, 0x1C},
    /*E*/ {0x7F, 0x49, 0x49, 0x49, 0x41},
    /*F*/ {0x7F, 0x09, 0x09, 0x09, 0x01},
    /*G*/ {0x3E, 0x41, 0x49, 0x49, 0x7A},
    /*H*/ {0x7F, 0x08, 0x08, 0x08, 0x7F},
    /*I*/ {0x00, 0x41, 0x7F, 0x41, 0x00},
    /*J*/ {0x20, 0x40, 0x41, 0x3F, 0x01},
    /*K*/ {0x7F, 0x08, 0x14, 0x22, 0x41},
    /*L*/ {0x7F, 0x40, 0x40, 0x40, 0x40},
    /*M*/ {0x7F, 0x02, 0x0C, 0x02, 0x7F},
    /*N*/ {0x7F, 0x04, 0x08, 0x10, 0x7F},
    /*O*/ {0x3E, 0x41, 0x41, 0x41, 0x3E},
    /*P*/ {0x7F, 0x09, 0x09, 0x09, 0x06},
    /*Q*/ {0x3E, 0x41, 0x51, 0x21, 0x5E},
    /*R*/ {0x7F, 0x09, 0x19, 0x29, 0x46},
    /*S*/ {0x46, 0x49, 0x49, 0x49, 0x31},
    /*T*/ {0x01, 0x01, 0x7F, 0x01, 0x01},
    /*U*/ {0x3F, 0x40, 0x40, 0x40, 0x3F},
    /*V*/ {0x1F, 0x20, 0x40, 0x20, 0x1F},
    /*W*/ {0x3F, 0x40, 0x38, 0x40, 0x3F},
    /*X*/ {0x63, 0x14, 0x08, 0x14, 0x63},
    /*Y*/ {0x07, 0x08, 0x70, 0x08, 0x07},
    /*Z*/ {0x61, 0x51, 0x49, 0x45, 0x43},
};

static const uint8_t font5x7_digits[10][5] = {
    /*0*/ {0x3E, 0x51, 0x49, 0x45, 0x3E},
    /*1*/ {0x00, 0x42, 0x7F, 0x40, 0x00},
    /*2*/ {0x42, 0x61, 0x51, 0x49, 0x46},
    /*3*/ {0x21, 0x41, 0x45, 0x4B, 0x31},
    /*4*/ {0x18, 0x14, 0x12, 0x7F, 0x10},
    /*5*/ {0x27, 0x45, 0x45, 0x45, 0x39},
    /*6*/ {0x3C, 0x4A, 0x49, 0x49, 0x30},
    /*7*/ {0x01, 0x71, 0x09, 0x05, 0x03},
    /*8*/ {0x36, 0x49, 0x49, 0x49, 0x36},
    /*9*/ {0x06, 0x49, 0x49, 0x29, 0x1E},
};

static const uint8_t font5x7_dot[5] = {0x00, 0x60, 0x60, 0x00, 0x00};

static void draw_char(int x, int y, char c, int scale, uint16_t color) {
  if (c == ' ')
    return;
  const uint8_t *g = NULL;
  if (c >= 'A' && c <= 'Z')
    g = font5x7[c - 'A'];
  else if (c >= 'a' && c <= 'z')
    g = font5x7[c - 'a'];
  else if (c >= '0' && c <= '9')
    g = font5x7_digits[c - '0'];
  else if (c == '.')
    g = font5x7_dot;
  else
    return;

  for (int col = 0; col < 5; col++) {
    for (int row = 0; row < 7; row++) {
      if (g[col] & (1 << row)) {
        lcd_fill_rect(x + col * scale, y + row * scale, scale, scale, color);
      }
    }
  }
}

static void draw_text(int x, int y, const char *s, int scale, uint16_t color) {
  int cx = x;
  while (*s) {
    draw_char(cx, y, *s, scale, color);
    cx += 6 * scale;
    s++;
  }
}

static void draw_text_centered(int cy_top, int box_x, int box_w, const char *s,
                               int scale, uint16_t color) {
  int text_w = (int)strlen(s) * 6 * scale;
  int x = box_x + (box_w - text_w) / 2;
  draw_text(x, cy_top, s, scale, color);
}

/* ====================== I2C / I2S / ES8311 ====================== */
static void i2c_init(void) {
  i2c_config_t conf = {
      .mode = I2C_MODE_MASTER,
      .sda_io_num = I2C_SDA,
      .scl_io_num = I2C_SCL,
      .sda_pullup_en = GPIO_PULLUP_ENABLE,
      .scl_pullup_en = GPIO_PULLUP_ENABLE,
      .master.clk_speed = 100000,
  };
  ESP_ERROR_CHECK(i2c_param_config(I2C_NUM_0, &conf));
  ESP_ERROR_CHECK(i2c_driver_install(I2C_NUM_0, conf.mode, 0, 0, 0));
}

static void i2s_init(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = 512;
  i2s_chan_handle_t tx_handle;
  ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle));
  i2s_std_config_t std_cfg = {
      .clk_cfg = {
          .sample_rate_hz = SAMPLE_RATE,
          .clk_src = I2S_CLK_SRC_DEFAULT,
          .mclk_multiple = I2S_MCLK_MULTIPLE_256,
      },
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_MONO),
      .gpio_cfg =
          {
              .mclk = I2S_MCLK,
              .bclk = I2S_BCLK,
              .ws = I2S_WS,
              .dout = I2S_DOUT,
              .din = I2S_DIN,
              .invert_flags = {.mclk_inv = false,
                               .bclk_inv = false,
                               .ws_inv = false},
          },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_enable(tx_handle));
  ESP_ERROR_CHECK(i2s_channel_enable(rx_handle));
}

static void es8311_codec_init(void) {
  es_handle = es8311_create(I2C_NUM_0, ES8311_ADDRRES_0);
  ESP_LOGI(TAG, "es8311_create done");
  es8311_clock_config_t clk_cfg = {
      .mclk_inverted = false,
      .sclk_inverted = false,
      .mclk_from_mclk_pin = true,
      .mclk_frequency = SAMPLE_RATE * 256,
      .sample_frequency = SAMPLE_RATE,
  };
  ESP_ERROR_CHECK(es8311_init(es_handle, &clk_cfg, ES8311_RESOLUTION_16,
                              ES8311_RESOLUTION_16));
  ESP_LOGI(TAG, "es8311_init done");
  ESP_ERROR_CHECK(es8311_microphone_config(es_handle, false));
  ESP_LOGI(TAG, "es8311_microphone_config done");
  ESP_ERROR_CHECK(es8311_microphone_gain_set(es_handle, ES8311_MIC_GAIN_24DB));
  ESP_LOGI(TAG, "es8311_microphone_gain_set done");
}

#define MIC_CHUNK_SAMPLES 256
typedef struct {
    int16_t samples[MIC_CHUNK_SAMPLES];
    size_t  count;
} mic_chunk_t;

static QueueHandle_t mic_queue;
static void mic_broadcast_task(void *arg);

static int16_t mic_buf[BUF_SAMPLES];

static void mic_capture_task(void *arg) {
  mic_chunk_t chunk;
  while (1) {
    if (tower_get_local_ptt()) {
      size_t bytes_read = 0;
      esp_err_t err = i2s_channel_read(rx_handle, chunk.samples, sizeof(chunk.samples), &bytes_read, pdMS_TO_TICKS(100));
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "mic_read timeout/error: %s (got %u/%u bytes)",
                 esp_err_to_name(err), (unsigned)bytes_read, (unsigned)sizeof(chunk.samples));
      } else if (bytes_read > 0) {
        chunk.count = bytes_read / sizeof(int16_t);
        xQueueSend(mic_queue, &chunk, portMAX_DELAY);
      }
    } else {
      vTaskDelay(pdMS_TO_TICKS(50));
      xQueueReset(mic_queue);
    }
  }
}
static void mic_broadcast_task(void *arg) {
  static uint16_t seq_num = 0;
  mic_chunk_t chunk;
  int sample_idx = 0;
  
  while (1) {
    if (tower_get_local_ptt()) {
      if (xQueueReceive(mic_queue, &chunk, portMAX_DELAY) == pdTRUE) {
        for (size_t i = 0; i < chunk.count; i++) {
          mic_buf[sample_idx++] = chunk.samples[i];
          
          if (sample_idx >= BUF_SAMPLES) {
            sample_idx = 0;
            int downsampled_samples = BUF_SAMPLES / 2;
            int frame_size = 8 + downsampled_samples * sizeof(int16_t);
            uint8_t *frame_buf = malloc(frame_size);
            if (frame_buf) {
              frame_buf[0] = 0; /* channel_id = 0 */
              frame_buf[1] = 0; /* sender_numeric_id = 0 */
              frame_buf[2] = (seq_num & 0xFF);
              frame_buf[3] = (seq_num >> 8) & 0xFF;
              frame_buf[4] = 0; /* reserved */
              frame_buf[5] = 0; /* reserved */
              frame_buf[6] = 0; /* reserved */
              frame_buf[7] = 0; /* reserved */
              seq_num++;

              static int16_t pre_emp_state = 0; 
              int16_t *pcm_out = (int16_t *)(frame_buf + 8);
              
              for (int j = 0; j < downsampled_samples; j++) {
                /* 1. Straight decimation (bypass low-pass anti-aliasing) */
                int32_t raw_downsampled = mic_buf[j * 2];
                
                /* 2. High-pass pre-emphasis filter */
                int32_t high_passed = raw_downsampled - (int32_t)(PRE_EMPHASIS_ALPHA * pre_emp_state);
                
                /* 3. Clip to avoid overflow */
                if (high_passed > 32767)  high_passed = 32767;
                if (high_passed < -32768) high_passed = -32768;
                
                pcm_out[j] = (int16_t)high_passed;
                pre_emp_state = raw_downsampled;
              }

              httpd_handle_t server_hd = tower_state_get_server_handle();
              if (server_hd) {
                int fds[MAX_CLIENTS];
                const char *calling_target = tower_state_get_tower_calling_target();
                int fd_count = tower_get_target_fds(calling_target, -1, fds, MAX_CLIENTS);
                for (int k = 0; k < fd_count; k++) {
                  safe_ws_send_async(server_hd, fds[k], HTTPD_WS_TYPE_BINARY, frame_buf, frame_size);
                }
              }
              free(frame_buf);
              tower_update_audio_timestamp(0);
            }
          }
        }
      }
    } else {
      sample_idx = 0;
      vTaskDelay(pdMS_TO_TICKS(50));
    }
  }
}

static float band_pp(int band) {
  int16_t lo = mic_buf[band * SAMPLES_PER_BAR], hi = lo;
  for (int i = 1; i < SAMPLES_PER_BAR; i++) {
    int16_t s = mic_buf[band * SAMPLES_PER_BAR + i];
    if (s < lo)
      lo = s;
    if (s > hi)
      hi = s;
  }
  return (float)(hi - lo);
}

static float normalize(float pp) {
  float n = (pp - NOISE_FLOOR) / (MAX_RANGE - NOISE_FLOOR);
  if (n < 0)
    n = 0;
  if (n > 1)
    n = 1;
  return n;
}

static uint16_t color_grad(float t) {
  uint8_t r = (uint8_t)(t * 255);
  uint8_t g = (uint8_t)((1.0f - t) * 255);
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | 0x10;
}

/* ====================== Home screen (Tower Status) ====================== */

/* State-change tracking for HOME screen redraw (avoids full-screen flicker) */
static char last_drawn_calling_target[32] = {0};
static bool last_drawn_ptt = false;
static bool last_drawn_busy = false;
static int last_drawn_clients = -1;
static bool last_drawn_wifi = false;        /* tracks connected/disconnected */
static uint32_t last_drawn_ip = 0xDEADBEEF; /* sentinel = never drawn */
static int64_t home_wave_last_draw = 0;

static void draw_home(void) {
  lcd_fill_rect(0, 0, LCD_W, LCD_H, 0x0000);

  /* 1. TITLE — "TOWER" centered, scale 2, y≈10-35 */
  draw_text_centered(10, 0, LCD_W, "TOWER", 2, 0xFFFF);

  /* 2. TWO-COLUMN ROW: CHANNEL (left) | PTT (right), y≈45-110 */
  /* Left column: 0 to 119, Right column: 120 to 239 */
  int y = 45;

  // CHANNEL Label
  draw_text(8, y, "CHANNEL", 1, 0x07E0); /* green label */

  // PTT Label
  draw_text(128, y, "PTT", 1, 0x07E0);

  int val_y = y + 15;

  // CHANNEL Value
  const char *current_target = tower_state_get_tower_calling_target();
  if (current_target && strlen(current_target) > 0) {
    int scale = (strlen(current_target) > 8) ? 1 : 2; // ~120px width limit
    draw_text(8, val_y, current_target, scale, 0xFFFF);
  }

  // PTT Value
  bool local_tx = tower_get_local_ptt();
  bool busy = tower_state_is_channel_busy();
  if (local_tx) {
    draw_text(128, val_y, "TX", 2, 0xF800); // red
  } else if (busy) {
    draw_text(128, val_y, "RX", 2, 0x07E0); // green
  } else {
    draw_text(128, val_y, "IDLE", 2, 0x2104); // dim gray
  }

  y += 50;

  /* 3. TWO-COLUMN ROW: CLIENT (left) | IP (right), y≈110-175 */
  // CLIENT Label
  draw_text(8, y, "CLIENT", 1, 0x07E0);
  // IP Label
  draw_text(128, y, "IP", 1, 0x07E0);

  val_y = y + 15;

  // CLIENT Value
  int cc = tower_get_connected_count();
  char cc_str[16];
  snprintf(cc_str, sizeof(cc_str), "%d", cc);
  draw_text(8, val_y, cc_str, 2, 0xFFFF);

  // IP Value
  if (wifi_sta_is_connected()) {
    esp_ip4_addr_t ip = wifi_sta_get_ip();
    uint32_t addr = ip.addr;
    uint8_t o0 = (uint8_t)(addr & 0xFF);
    uint8_t o1 = (uint8_t)((addr >> 8) & 0xFF);
    uint8_t o2 = (uint8_t)((addr >> 16) & 0xFF);
    uint8_t o3 = (uint8_t)((addr >> 24) & 0xFF);
    char ip_str[32];
    // Using scale 1 to fit 15 chars in ~120px (15 * 6 = 90px)
    snprintf(ip_str, sizeof(ip_str), "%d.%d.%d.%d", o0, o1, o2, o3);
    draw_text(128, val_y, ip_str, 1, 0xFFFF);
  } else {
    draw_text(128, val_y, "WAIT", 1, 0xFD20); /* amber = waiting */
  }

  y += 50;

  /* 4. FULL-WIDTH ROW: WIFI, y≈175-210 */
  draw_text(8, y, "WIFI", 1, 0x07E0);
  val_y = y + 15;
  
  wifi_ap_record_t ap_info;
  char ssid_display[33] = "UNKNOWN";
  if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
    snprintf(ssid_display, sizeof(ssid_display), "%s", ap_info.ssid);
  }

  if (wifi_sta_is_connected()) {
    draw_text(8, val_y, ssid_display, 1, 0xFFFF);
  } else {
    draw_text(8, val_y, "CONNECTING", 1, 0xFD20);
  }

  /* 5. TWO BOXED PANELS: EQ MIC (left) | EQ SPK (right), y≈215-315 */
  /* Draw borders */
  int box_y = 215;
  int box_h = 90;
  int mic_x = 5;
  int mic_w = 110;
  int spk_x = 125;
  int spk_w = 110;

  // MIC Box Border
  lcd_fill_rect(mic_x, box_y, mic_w, 1, 0xFFFF);
  lcd_fill_rect(mic_x, box_y + box_h, mic_w, 1, 0xFFFF);
  lcd_fill_rect(mic_x, box_y, 1, box_h, 0xFFFF);
  lcd_fill_rect(mic_x + mic_w - 1, box_y, 1, box_h + 1, 0xFFFF);
  draw_text_centered(box_y - 10, mic_x, mic_w, "MIC", 1, 0x07E0);

  // SPK Box Border
  lcd_fill_rect(spk_x, box_y, spk_w, 1, 0xFFFF);
  lcd_fill_rect(spk_x, box_y + box_h, spk_w, 1, 0xFFFF);
  lcd_fill_rect(spk_x, box_y, 1, box_h, 0xFFFF);
  lcd_fill_rect(spk_x + spk_w - 1, box_y, 1, box_h + 1, 0xFFFF);
  draw_text_centered(box_y - 10, spk_x, spk_w, "SPK", 1, 0x07FF);
}

/* ====================== HOME dual waveform display ====================== */
#define WAVE_MIC_Y 216 /* inside MIC box */
#define WAVE_RX_Y 216  /* inside SPK box */
#define WAVE_ZONE_H 88 /* inside box */

/*
 * Recalculate WAVE_BARS for the 108px available width inside the box.
 * bar_w = 108 / WAVE_BARS.
 * Let's choose 27 bars: 27 * 4 = 108px exact fit!
 */
#define GRID_WAVE_BARS 27
#define WAVE_IDLE_COLOR 0x2104 /* dim grey when flat/idle */
#define RX_STALE_US 500000LL   /* 500 ms: RX wave goes flat if no new frame */

static int prev_mic_half[GRID_WAVE_BARS];
static int prev_rx_half[GRID_WAVE_BARS];

static void draw_waveform_zone(int zone_x, int zone_y, int zone_w, int zone_h,
                               float *levels, int *prev_half) {
  int bar_w = zone_w / GRID_WAVE_BARS;
  int center = zone_y + zone_h / 2;
  int max_half = zone_h / 2 - 1;
  if (max_half < 1)
    max_half = 1;

  for (int b = 0; b < GRID_WAVE_BARS; b++) {
    float n = levels[b];
    if (n < 0.0f)
      n = 0.0f;
    if (n > 1.0f)
      n = 1.0f;
    int half_h = (int)(n * max_half);
    if (half_h < 1)
      half_h = 1; /* always show a 1px idle line */
    int x = zone_x + b * bar_w;

    if (half_h != prev_half[b]) {
      int old_h = prev_half[b];
      uint16_t c = (n > 0.03f) ? color_grad(n) : WAVE_IDLE_COLOR;

      if (old_h > half_h) {
        /* Shrinking — erase the top/bottom strips that are now empty */
        lcd_fill_rect(x, center - old_h, bar_w - 1, old_h - half_h, 0x0000);
        lcd_fill_rect(x, center + half_h, bar_w - 1, old_h - half_h, 0x0000);
      }
      /* Draw the current bar (overpaints centre, corrects colour) */
      lcd_fill_rect(x, center - half_h, bar_w - 1, 2 * half_h + 1, c);
      prev_half[b] = half_h;
    }
  }
}

static void draw_home_grid_waves(void) {
  float mic_levels[GRID_WAVE_BARS];
  float rx_levels[GRID_WAVE_BARS];

  /* --- MIC WAVE --- */
  bool ptt_on = tower_get_local_ptt();
  if (ptt_on) {
    /* We have BUF_SAMPLES mapped to 48 bars usually. We map them to 27 bars
     * now. */
    for (int b = 0; b < GRID_WAVE_BARS; b++) {
      // Map 27 bars to 48 actual bands
      int mapped_band = (b * NUM_BARS) / GRID_WAVE_BARS;
      mic_levels[b] = normalize(band_pp(mapped_band));
    }

    tower_update_audio_timestamp(0);
  } else {
    for (int b = 0; b < GRID_WAVE_BARS; b++)
      mic_levels[b] = 0.0f;
  }

  /* --- RX WAVE --- */
  int64_t now_us = esp_timer_get_time();
  bool rx_fresh = (now_us - audio_relay_last_rx_time_us) < RX_STALE_US;
  if (rx_fresh && audio_relay_incoming_amplitude > 0) {
    float rx_n = (float)audio_relay_incoming_amplitude / 32767.0f;
    if (rx_n > 1.0f)
      rx_n = 1.0f;
    for (int b = 0; b < GRID_WAVE_BARS; b++) {
      float phase = (float)b / (float)GRID_WAVE_BARS * 3.14159f;
      rx_levels[b] = rx_n * (0.55f + 0.45f * sinf(phase));
    }
  } else {
    for (int b = 0; b < GRID_WAVE_BARS; b++)
      rx_levels[b] = 0.0f;
  }

  int mic_x = 6;
  int mic_w = 108; // 27 * 4
  int spk_x = 126;
  int spk_w = 108; // 27 * 4

  draw_waveform_zone(mic_x, WAVE_MIC_Y, mic_w, WAVE_ZONE_H, mic_levels,
                     prev_mic_half);
  draw_waveform_zone(spk_x, WAVE_RX_Y, spk_w, WAVE_ZONE_H, rx_levels,
                     prev_rx_half);
}

/* ====================== NEW: Tower ATC keyboard state ======================
 */

/* Tower's PTT toggle state (serial can't do press-and-hold, so we toggle) */
static bool tower_ptt_active = false;
static int64_t tower_local_ptt_start_time = 0;

static void print_keyboard_help(void) {
  ESP_LOGI(TAG, "");
  ESP_LOGI(TAG, "===== KEYBOARD COMMAND REFERENCE =====");
  ESP_LOGI(TAG, "  --- Push-to-Talk ---");
  ESP_LOGI(TAG, "  p  = Toggle PTT (start/stop transmitting)");
  ESP_LOGI(TAG, "       (serial can't hold keys, so PTT is a toggle)");
  ESP_LOGI(TAG, "  ?  = Print this help");
  ESP_LOGI(TAG, "======================================");
  ESP_LOGI(TAG, "");
}

/* ====================== Serial command nav ====================== */
static int serial_nav_check(void) {
  uint8_t c;
  int len = uart_read_bytes(UART_NUM_0, &c, 1, 0); // 0 ticks = non-blocking
  if (len <= 0)
    return 0;

  if (c == '\r' || c == '\n')
    return 0; // ignore Enter keystrokes

  /* ---- NEW: keyboard help ---- */
  if (c == '?') {
    print_keyboard_help();
    return 0; /* no state change, just printed help */
  }

  /* ---- NEW: PTT toggle (KEYBOARD-ONLY) ---- */
  if (c == 'p' || c == 'P') {
    // Toggle the local state
    bool next_ptt_state = !tower_ptt_active;
    
    httpd_handle_t server_hd = tower_state_get_server_handle();
    int fds[MAX_CLIENTS];
    int fd_count = 0;
    if (server_hd) {
      fd_count = tower_get_all_client_fds(fds, MAX_CLIENTS);
    }
    
    if (tower_set_local_ptt(next_ptt_state)) {
      // Guardrail accepted the state change
      tower_ptt_active = next_ptt_state;

      if (tower_ptt_active) {
        ESP_LOGI(TAG, ">>> PTT ON  <<< (target: ALL)");
        tower_local_ptt_start_time = esp_timer_get_time();

        if (server_hd) {
          tower_log_event("PTT_START", "TOWER", "");
          char log_event_buf[256];
          snprintf(log_event_buf, sizeof(log_event_buf), "{\"type\":\"log_event\",\"timestamp\":%lld,\"event\":\"PTT_START\",\"role\":\"TOWER\",\"detail\":\"\"}", (long long)(tower_local_ptt_start_time / 1000));
          for (int i = 0; i < fd_count; i++) {
            if (fds[i] != -1) {
              safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                                 (const uint8_t *)log_event_buf,
                                 strlen(log_event_buf));
            }
          }

          const char *target = tower_state_get_tower_calling_target();
          if (!target || target[0] == '\0') {
              target = "ALL";
          }
          char broadcast_buf[256];
          snprintf(broadcast_buf, sizeof(broadcast_buf),
                   "{\"type\":\"transmit_start\",\"by\":\"TOWER\",\"calling\":\"%s\"}",
                   target);
          bool is_all = (strcmp(target, "ALL") == 0);
          for (int i = 0; i < fd_count; i++) {
            if (fds[i] != -1) {
              bool should_send = is_all;
              if (!should_send) {
                tower_client_t *c = tower_get_client_by_fd(fds[i]);
                if (c && strcmp(c->role_name, target) == 0) {
                  should_send = true;
                }
              }
              if (should_send) {
                safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                                   (const uint8_t *)broadcast_buf,
                                   strlen(broadcast_buf));
              }
            }
          }
        }
      } else {
        ESP_LOGI(TAG, ">>> PTT OFF <<<");
        int64_t duration_us = esp_timer_get_time() - tower_local_ptt_start_time;
        int duration_ms = (int)(duration_us / 1000);
        int64_t timestamp_ms = esp_timer_get_time() / 1000;

        if (server_hd) {
          char dur_str[32];
          snprintf(dur_str, sizeof(dur_str), "%d", duration_ms);
          tower_log_event("PTT_STOP", "TOWER", dur_str);
          
          char log_event_buf[256];
          snprintf(log_event_buf, sizeof(log_event_buf), "{\"type\":\"log_event\",\"timestamp\":%lld,\"event\":\"PTT_STOP\",\"role\":\"TOWER\",\"detail\":\"%s\"}", (long long)timestamp_ms, dur_str);
          for (int i = 0; i < fd_count; i++) {
            if (fds[i] != -1) {
              safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                                 (const uint8_t *)log_event_buf,
                                 strlen(log_event_buf));
            }
          }

          char broadcast_buf[256];
          snprintf(broadcast_buf, sizeof(broadcast_buf),
                   "{\"type\":\"transmit_stop\",\"by\":\"TOWER\"}");
          for (int i = 0; i < fd_count; i++) {
            if (fds[i] != -1) {
              safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                                 (const uint8_t *)broadcast_buf,
                                 strlen(broadcast_buf));
            }
          }

          char comm_log_buf[300];
          snprintf(comm_log_buf, sizeof(comm_log_buf),
                   "{\"type\":\"comm_log\",\"by\":\"TOWER\",\"calling\":"
                   "\"ALL\",\"timestamp\":%lld,\"duration_ms\":%d}",
                   (long long)timestamp_ms, duration_ms);
          for (int i = 0; i < fd_count; i++) {
            if (fds[i] != -1) {
              safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                                 (const uint8_t *)comm_log_buf,
                                 strlen(comm_log_buf));
            }
          }
        }
      }
      return 1;
    } else {
      // Guardrail rejected it
      ESP_LOGW(TAG, "PTT rejected: channel busy");
      const char* active_role = tower_get_active_talker_name();
      if (!active_role) active_role = "unknown";
      tower_log_event("PTT_DENIED", "TOWER", active_role);
      
      if (server_hd) {
        int64_t timestamp_ms = esp_timer_get_time() / 1000;
        char log_event_buf[256];
        snprintf(log_event_buf, sizeof(log_event_buf), "{\"type\":\"log_event\",\"timestamp\":%lld,\"event\":\"PTT_DENIED\",\"role\":\"TOWER\",\"detail\":\"%s\"}", (long long)timestamp_ms, active_role);
        for (int i = 0; i < fd_count; i++) {
          if (fds[i] != -1) {
            safe_ws_send_async(server_hd, fds[i], HTTPD_WS_TYPE_TEXT,
                               (const uint8_t *)log_event_buf,
                               strlen(log_event_buf));
          }
        }
      }
      return 0;
    }
  }

  return 0;
}

/* ====================== Main loop ====================== */
void app_main(void) {
  // Install UART driver on the console UART so we can read incoming bytes
  // non-blocking (it's already used for log output; this just adds RX read
  // capability)
  uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);

  /* ---- NEW: Initialize NVS (required by WiFi) ---- */
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);
  ESP_LOGI(TAG, "nvs_flash_init done");

  /* ---- NEW: Start WiFi AP ---- */
  wifi_ap_init();
  ESP_LOGI(TAG, "wifi_ap_init done");

  /* ---- NEW: Start HTTP/WebSocket server, then init tower state ---- */
  httpd_handle_t httpd = web_server_start();
  ESP_LOGI(TAG, "web_server_start done");
  tower_state_init(httpd);
  ESP_LOGI(TAG, "tower_state_init done");

  lcd_init();
  ESP_LOGI(TAG, "lcd_init done");

#include "boot_logo.h"
  draw_boot_splash(panel_handle);
  i2c_init();
  ESP_LOGI(TAG, "i2c_init done");
  i2s_init();
  ESP_LOGI(TAG, "i2s_init done");
  es8311_codec_init();
  ESP_LOGI(TAG, "es8311_codec_init done");

  mic_queue = xQueueCreate(8, sizeof(mic_chunk_t));
  xTaskCreate(mic_capture_task, "mic_cap", 4096, NULL, 15, NULL);
  xTaskCreate(mic_broadcast_task, "mic_bcast", 4096, NULL, 14, NULL);

  /* ---- NEW: Print keyboard help on boot ---- */
  print_keyboard_help();

  draw_home();
  ESP_LOGI(TAG, "draw_home done, entering main loop");

  int loop_count = 0;
  int64_t last_heartbeat = esp_timer_get_time();

  while (1) {
    int serial_acted = serial_nav_check();
    loop_count++;

    if (serial_acted) {
      draw_home();
      vTaskDelay(pdMS_TO_TICKS(50));
    }

    int64_t now = esp_timer_get_time();
    if (now - last_heartbeat > 1000000) { // every ~1s
      ESP_LOGD(TAG, "heartbeat: loop_count=%d state=%d", loop_count, state);
      loop_count = 0;
      last_heartbeat = now;
    }

    switch (state) {
    case STATE_HOME: {
      /* State-change-driven redraw: only repaint when values actually change */
      const char *cur_calling_target_ptr =
          tower_state_get_tower_calling_target();
      const char *cur_calling_target =
          cur_calling_target_ptr ? cur_calling_target_ptr : "";

      bool cur_ptt = tower_get_local_ptt();
      bool cur_busy = tower_state_is_channel_busy();
      int cur_cc = tower_get_connected_count();
      bool cur_wifi = wifi_sta_is_connected();
      uint32_t cur_ip = cur_wifi ? wifi_sta_get_ip().addr : 0;

      if (strcmp(cur_calling_target, last_drawn_calling_target) != 0 ||
          cur_ptt != last_drawn_ptt || cur_busy != last_drawn_busy ||
          cur_cc != last_drawn_clients || cur_wifi != last_drawn_wifi ||
          cur_ip != last_drawn_ip) {

        draw_home();

        strncpy(last_drawn_calling_target, cur_calling_target,
                sizeof(last_drawn_calling_target) - 1);
        last_drawn_calling_target[sizeof(last_drawn_calling_target) - 1] = '\0';

        last_drawn_ptt = cur_ptt;
        last_drawn_busy = cur_busy;
        last_drawn_clients = cur_cc;
        last_drawn_wifi = cur_wifi;
        last_drawn_ip = cur_ip;
        /* Reset waveform dirty-rect state after full redraw */
        memset(prev_mic_half, 0, sizeof(prev_mic_half));
        memset(prev_rx_half, 0, sizeof(prev_rx_half));
      }

      /* Dual waveforms: update on their own ~100ms cadence */
      int64_t now_wave = esp_timer_get_time();
      if (now_wave - home_wave_last_draw > 100000LL) {
        draw_home_grid_waves();
        home_wave_last_draw = now_wave;
      }
      break;
    }
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}
