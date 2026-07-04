#ifndef BOOT_LOGO_ASSETS_H
#define BOOT_LOGO_ASSETS_H

#include <stdint.h>

/*
 * ============================================================================
 * BOOT LOGO ASSETS API
 * ============================================================================
 * IMPORTANT: REPLACEABILITY REQUIREMENT
 * 
 * If you are swapping this logo for another client (e.g. an aviation institute),
 * you ONLY need to update the variables in boot_logo_assets.c. The animation
 * rendering logic dynamically adapts to these values.
 * 
 * What you need to replace:
 * 1. `logo_wordmark_bitmap`: The static RGB565 image array (e.g., the wordmark).
 * 2. `logo_wordmark_width` / `logo_wordmark_height`: Dimensions of the bitmap.
 * 3. `logo_arc_coords`: A precomputed array of [x, y] coordinates representing
 *    the line/swoosh to be incrementally animated. 
 * 4. `logo_arc_num_coords`: The number of coordinate pairs in the array.
 * ============================================================================
 */

extern const uint16_t logo_wordmark_bitmap[];
extern const int logo_wordmark_width;
extern const int logo_wordmark_height;

extern const int16_t logo_arc_coords[][2];
extern const int logo_arc_num_coords;

#endif // BOOT_LOGO_ASSETS_H
