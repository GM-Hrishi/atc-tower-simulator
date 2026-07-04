#ifndef BOOT_LOGO_H
#define BOOT_LOGO_H

#include "esp_lcd_types.h"

/*
 * Draws the animated boot splash screen.
 * - Displays a static wordmark bitmap.
 * - Animates an arc drawing incrementally over exactly 1.5 seconds.
 * 
 * @param panel The initialized LCD panel handle to draw to.
 */
void draw_boot_splash(esp_lcd_panel_handle_t panel);

#endif // BOOT_LOGO_H
