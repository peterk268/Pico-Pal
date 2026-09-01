/*----------------------------------------------*/
/* TJpgDec System Configurations R0.03          */
/*----------------------------------------------*/
/* Local config for the RP2350 GBC photo viewer (see jpeg.h). This copy of
   TJpgDec is vendored from ext/lvgl/src/extra/libs/sjpg (LVGL's LV_USE_SJPG
   gate removed) so the LVGL image-decoder plumbing stays off: jpeg.h drives
   jd_prepare()/jd_decomp() directly and scales into a screen-sized buffer. */

#define	JD_SZBUF		2048
/* Size of the stream input buffer. A multiple of 512 so every refill is a
   whole-sector f_read straight out of FatFs (no per-call sector staging). */

#define JD_FORMAT		1
/* Output pixel format.
/  0: RGB888 (24-bit/pix)
/  1: RGB565 (16-bit/pix)   <- what the panel and lv_img_dsc_t want
/  2: Grayscale (8-bit/pix)
*/

#define	JD_USE_SCALE	1
/* Output descaling (1/1, 1/2, 1/4, 1/8). Required: it is what keeps a
   multi-megapixel phone photo out of a 160x144 device's heap. */

#define JD_TBLCLIP		1
/* Table conversion for saturation arithmetic: ~1KB of flash, a bit faster. */

#define JD_FASTDECODE	1
/* 0: basic (8/16-bit MCUs)
/  1: + 32-bit barrel shifter  <- RP2350
/  2: + huffman decode LUTs (wants another ~6KB of the work pool)
*/
