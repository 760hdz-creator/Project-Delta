/* HD movies (hdmovie.c): upscaled pictures in place of the game's 512x512 movie pictures. */
#include <stdint.h>
/* the game's decoder writes the picture of this time (ms) of this file into the surface at this physical address (hle.c) */
void hdmovie_show(const char *guest_path, uint32_t ms, uint32_t addr);
void hdmovie_close(const char *guest_path);   /* a file was closed (fs.c) */
/* The picture that replaces the surface at addr: RGBA8, *w x *h, or NULL if there is none. The memory stays valid until the next
 * call. *index is different for each picture (of each movie). */
const uint8_t *hdmovie_frame(uint32_t addr, uint32_t *w, uint32_t *h, uint32_t *index);
/* RC_HDMLOG=1: logs how far the HD picture just given is from the game's picture (YUY2) */
void hdmovie_check(const uint8_t *hd, uint32_t hd_w, uint32_t hd_h, uint32_t index, const uint8_t *yuy2, uint32_t w, uint32_t h,
                   uint32_t pitch);
