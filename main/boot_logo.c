#include "boot_logo.h"
#include "boot_logo_assets.h"
#include "esp_timer.h"
#include "esp_lcd_panel_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void draw_pixel(esp_lcd_panel_handle_t panel, int x, int y, uint16_t color) {
    static uint16_t dma_color;
    dma_color = color;
    esp_lcd_panel_draw_bitmap(panel, x, y, x + 1, y + 1, &dma_color);
}

void draw_boot_splash(esp_lcd_panel_handle_t panel) {
    // 1. Draw the static wordmark
    // Calculate centered position for a 320x240 screen (assuming landscape)
    int screen_w = 240;
    int screen_h = 320;
    int start_x = (screen_w - logo_wordmark_width) / 2;
    int start_y = (screen_h - logo_wordmark_height) / 2 + 20; // Slightly below center
    
    // Draw the static wordmark bitmap
    esp_lcd_panel_draw_bitmap(panel, start_x, start_y, 
                              start_x + logo_wordmark_width, 
                              start_y + logo_wordmark_height, 
                              logo_wordmark_bitmap);
    
    // 2. Animate the arc over 1.5 seconds
    int64_t start_time = esp_timer_get_time();
    int64_t duration_us = 1500000; // 1.5 seconds
    
    int last_drawn_index = 0;
    
    while (true) {
        int64_t elapsed = esp_timer_get_time() - start_time;
        if (elapsed > duration_us) {
            elapsed = duration_us;
        }
        
        // Calculate progress (0.0 to 1.0)
        float progress = (float)elapsed / duration_us;
        int target_index = (int)(progress * logo_arc_num_coords);
        
        // Draw all new coordinates up to the target index
        while (last_drawn_index < target_index && last_drawn_index < logo_arc_num_coords) {
            int px = logo_arc_coords[last_drawn_index][0];
            int py = logo_arc_coords[last_drawn_index][1];
            
            // Interpolate color from purple (e.g. 0x8010) to teal (e.g. 0x0410) based on index
            // This is a placeholder RGB565 gradient logic
            uint16_t color = 0x8010; 
            
            draw_pixel(panel, px, py, color);
            last_drawn_index++;
        }
        
        if (elapsed >= duration_us) {
            break;
        }
        
        vTaskDelay(pdMS_TO_TICKS(10)); // Yield and control framerate
    }
}
