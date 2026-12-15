#ifndef _cropmarks_h_
#define _cropmarks_h_
/**
 * @brief Set custom movie cropmarks in LiveView
 *
 * @param x X coordinate
 * @param y Y coordinate
 * @param w Width
 * @param h Height
 * @addtogroup cropmarks
 */
void set_movie_cropmarks(int x, int y, int w, int h);
/**
 * @brief Reset LiveView movie cropmarks
 */
void reset_movie_cropmarks();

#define PHOTO_CROPMARKS_DIMMED  0   /* area outside the crop: darkened */
#define PHOTO_CROPMARKS_BLACK   1   /* area outside the crop: hidden */
#define PHOTO_CROPMARKS_FRAME   2   /* just a line around the crop */

/**
 * @brief Show a centered crop frame in LiveView, photo mode only
 *
 * Assumes the picture has the same shape as the LiveView image.
 *
 * @param ratio_w Shape of the crop, e.g. 16 and 9.  0 = no frame.
 * @param ratio_h
 * @param style PHOTO_CROPMARKS_*
 */
void set_photo_cropmarks(int ratio_w, int ratio_h, int style);

void crop_set_dirty(int redraw_timeout);

#endif
