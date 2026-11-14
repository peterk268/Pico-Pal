/*
 * SMS Plus - Sega Master System / Game Gear emulator
 * Copyright (C) 1998-2007 Charles MacDonald (released under the GNU GPL,
 * version 2 or any later version).
 * Modified by Frank Hoedemakers for pico-smsplus (GPLv3), taken at commit
 * 5697fe6 (2026-11-08); the original header of this file had been removed.
 * Modified for RP2350-GBC (GPLv3): see ext/smsplus/README.md for the changes.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version. It is distributed WITHOUT ANY WARRANTY; see the GNU
 * General Public License for details.
 */

#include "shared.h"

/* Background drawing function */
void (*render_bg)(int line);

/* Pointer to output buffer */
uint8 *linebuf;

/* Precalculated pixel table */
//uint16 pixel[PALETTE_SIZE];


#define ALIGN_DWORD 1 // esp doesn't support unaligned word writes

// int16 cachePtr[512 * 4];            //(tile+attr<<9) -> cache tile store index (i<<6); -1 if not cached
// uint8 cacheStore[CACHEDTILES * 64]; // Tile store
// uint8 cacheStoreUsed[CACHEDTILES];  // Marks if a tile is used
int16 *cachePtr;                        //(tile+attr<<9) -> cache tile store index (i<<6); -1 if not cached
uint8 *cacheStore;                      // Tile store    
uint8 *cacheStoreUsed;                  // Marks if a tile is used

// Share memory for using in main.cpp and menu.cpp when emulator is not running
// uint8_t *getcachestorefromemulator(size_t *size) {
//     *size = CACHEDTILES * 64;
//     printf("Acquired cacheStore from emulator: %d bytes\n", *size);
//     return cacheStore;
// }
uint8 is_vram_dirty;

int cacheKillPtr = 0;
int freePtr = 0;
uint32 gg_cache_evictions;   /* tile cache overflows (debug count) */

/* Pixel look-up table */
// uint8 lut[0x10000];
#include "lut.h"

/* Attribute expansion table */
uint32 atex[4] =
    {
        0x00000000,
        0x10101010,
        0x20202020,
        0x30303030,
};

/* Display sizes */
int vp_vstart;
int vp_vend;
int vp_hstart;
int vp_hend;

void render_bg_sms(int line);

void render_bg_gg(int line);

void render_obj(int line);

void palette_sync(int index);

void render_reset(void);

void render_init(void);

void in_ram(vramMarkTileDirty)(int index)
{
    int i = index;
    while (i < 0x800)
    {
        if (cachePtr[i] != -1)
        {
            freePtr = cachePtr[i] >> 6;
            //			printf("Freeing cache loc %d for tile %d\n", freePtr, index);
            cacheStoreUsed[freePtr] = 0;
            cachePtr[i] = -1;
        }
        i += 0x200;
    }
}


uint8 *in_ram(getCache)(int tile, int attr)
{
    int n, i, x, y, c;
    int b0, b1, b2, b3;
    int i0, i1, i2, i3;
    int p;
    // See if we have this in cache.
    if (cachePtr[tile + (attr << 9)] != -1)
        return &cacheStore[cachePtr[tile + (attr << 9)]];

    // Nope! Generate cache tile.
    // Find free cache idx first.
    do
    {
        i = freePtr;
        n = 0;
        while (cacheStoreUsed[i] && n < CACHEDTILES)
        {
            i++;
            n++;
            if (i == CACHEDTILES)
                i = 0;
        }

        if (n == CACHEDTILES)
        {
            /* Out of cache: evict. Counted, not printed (tools/gg_host
               reports it; each tile is drawn as soon as it is fetched, so an
               eviction costs time, not pixels). */
            gg_cache_evictions++;
            // Crap, out of cache. Kill a tile.
            vramMarkTileDirty(cacheKillPtr++);
            if (cacheKillPtr >= 512)
                cacheKillPtr = 0;
            i = freePtr;
        }
    } while (cacheStoreUsed[i]);
    // Okay, somehow we have a free cache tile in i now.
    cacheStoreUsed[i] = 1;
    cachePtr[tile + (attr << 9)] = i << 6;

    //	printf("Generating cache loc %d for tile %d attr %d\n", i, tile, attr);
    // Calculate tile
    for (y = 0; y < 8; y += 1)
    {
        b0 = vdp.vram[(tile << 5) | (y << 2) | (0)];
        b1 = vdp.vram[(tile << 5) | (y << 2) | (1)];
        b2 = vdp.vram[(tile << 5) | (y << 2) | (2)];
        b3 = vdp.vram[(tile << 5) | (y << 2) | (3)];
        for (x = 0; x < 8; x += 1)
        {
            i0 = (b0 >> (x ^ 7)) & 1;
            i1 = (b1 >> (x ^ 7)) & 1;
            i2 = (b2 >> (x ^ 7)) & 1;
            i3 = (b3 >> (x ^ 7)) & 1;

            c = (i3 << 3 | i2 << 2 | i1 << 1 | i0);
            if (attr == 0)
                cacheStore[(i << 6) | (y << 3) | (x)] = c;
            if (attr == 1)
                cacheStore[(i << 6) | (y << 3) | (x ^ 7)] = c;
            if (attr == 2)
                cacheStore[(i << 6) | ((y ^ 7) << 3) | (x)] = c;
            if (attr == 3)
                cacheStore[(i << 6) | ((y ^ 7) << 3) | (x ^ 7)] = c;
        }
    }
    return &cacheStore[i << 6];
}

/* Macros to access memory 32-bits at a time (from MAME's drawgfx.c) */

#ifdef ALIGN_DWORD

static __inline__ uint32 in_ram(read_dword)(void *address)
{
    if ((uint32)address & 3)
    {
#ifdef LSB_FIRST /* little endian version */
        return (*((uint8 *)address) +
                (*((uint8 *)address + 1) << 8) +
                (*((uint8 *)address + 2) << 16) +
                (*((uint8 *)address + 3) << 24));
#else /* big endian version */
        return (*((uint8 *)address + 3) +
                (*((uint8 *)address + 2) << 8) +
                (*((uint8 *)address + 1) << 16) +
                (*((uint8 *)address) << 24));
#endif
    }
    else
        return *(uint32 *)address;
}

static __inline__ void in_ram(write_dword)(void *address, uint32 data)
{
    if ((uint32)address & 3)
    {
#ifdef LSB_FIRST
        *((uint8 *)address) = data;
        *((uint8 *)address + 1) = (data >> 8);
        *((uint8 *)address + 2) = (data >> 16);
        *((uint8 *)address + 3) = (data >> 24);
#else
        *((uint8 *)address + 3) = data;
        *((uint8 *)address + 2) = (data >> 8);
        *((uint8 *)address + 1) = (data >> 16);
        *((uint8 *)address) = (data >> 24);
#endif
        return;
    }
    else
        *(uint32 *)address = data;
}

#else
#define read_dword(address) *(uint32 *)address
#define write_dword(address, data) *(uint32 *)address = data
#endif

/****************************************************************************/

/* Initialize the rendering data */
void render_init(void)
{
#if 0
    int bx, sx, b, s, bp, bf, sf, c;

    /* Generate 64k of data for the look up table */
    for(bx = 0; bx < 0x100; bx += 1)
    {
        for(sx = 0; sx < 0x100; sx += 1)
        {
            /* Background pixel */
            b  = (bx & 0x0F);

            /* Background priority */
            bp = (bx & 0x20) ? 1 : 0;

            /* Full background pixel + priority + sprite marker */
            bf = (bx & 0x7F);

            /* Sprite pixel */
            s  = (sx & 0x0F);

            /* Full sprite pixel, w/ palette and marker bits added */
            sf = (sx & 0x0F) | 0x10 | 0x40;

            /* Overwriting a sprite pixel ? */
            if(bx & 0x40)
            {
                /* Return the input */
                c = bf;
            }
            else if(bp && b && s)
            {
                /* A sprite pixel hidden by a high priority tile still counts
                   for the collision flag, so mark it: Fantastic Dizzy times its
                   mid-screen palette change on two sprites hidden this way. */
                c = bf | 0x40;
            }
            else
            {
                /* Work out priority and transparency for both pixels */
                c = bp ? b ? bf : s ? sf : bf : s ? sf : bf;
            }

            /* Store result */
            lut[(bx << 8) | (sx)] = c;
        }
    }

#endif
    render_reset();
}

/* Reset the rendering data */
void in_ram(render_reset)(void)
{
    int i;

    /* Clear display bitmap */
    // memset(bitmap.data, 0, bitmap.pitch * bitmap.height);
    __builtin_memset(bitmap.data, 0, bitmap.pitch);

    /* Clear palette */
    for (i = 0; i < PALETTE_SIZE; i += 1)
    {
        palette_sync(i);
    }

    /* Invalidate pattern cache (not allocated for SG-1000) */
    if (!IS_SG)
    {
        for (i = 0; i < 512 * 4; i++)
            cachePtr[i] = -1;
        /* RP2350-GBC: free every slot too. With the index cleared first,
           vramMarkTileDirty() below finds nothing to free, so the used flags
           of a previous run stayed set; once all were set, getCache()'s
           overflow path could never free one and spun forever. Only reachable
           after a reset or state load, never at power-on. */
        memset(cacheStoreUsed, 0, CACHEDTILES);
        freePtr = 0;
        for (i = 0; i < 512; i++)
            vramMarkTileDirty(i);
    }

    /* Set up viewport size */
    if (IS_GG)
    {
        vp_vstart = 24;
        vp_vend = 168;
        vp_hstart = 6;
        vp_hend = 26;
    }
    else
    {
        vp_vstart = 0;
        vp_vend = 192;
        vp_hstart = 0;
        vp_hend = 32;
    }

    /* Pick render routine */
    render_bg = IS_GG ? render_bg_gg : render_bg_sms;
}

extern void sms_render_line(int line, const uint8_t *buffer);

/* The viewport and output line offset of the current frame. They are fixed at
   its first line, so that every frame hands sms_render_line() the same run of
   line numbers even when a game changes mode halfway down: in line-buffer mode
   the DVI driver takes one line per call. */
static int frame_vstart, frame_vend, frame_shift;

/* Lines in the current frame's picture (Master System: 192 or 224), fixed at
   its first line like the viewport: sms_render_line() line numbers run
   0..render_frame_h-1. RP2350-GBC addition (cores/gg/gg_system.c reads it). */
int render_frame_h = 192;

/* Draw a line of the display */
void in_ram(render_line)(int line)
{
    if (line == 0)
    {
        if (IS_224_MODE)
        {
            /* RP2350-GBC: the whole 224-line Master System picture is shown
               (scaled to 280 of the 288 panel lines); pico-smsplus showed 212
               and shifted by 6. The Game Gear screen shows the same window of
               the TV picture as in the 192-line mode, which starts at active
               line 40 instead of 24. */
            frame_shift = IS_GG ? 16 : 0;
            frame_vstart = IS_GG ? vp_vstart + 16 : 0;
            frame_vend = IS_GG ? vp_vend + 16 : 224;
        }
        else
        {
            frame_shift = 0;
            frame_vstart = vp_vstart;
            frame_vend = vp_vend;
        }
        render_frame_h = frame_vend - frame_vstart;
    }

    /* Ensure we're within the viewport range */
    if ((line < frame_vstart) || (line >= frame_vend)) {
        // Hack to render emulator display center correctly vertically by drawing black lines on top and bottom.
        render_sprite_flags(line);   /* Game Gear: active lines outside the window */
        sms_render_line(line - frame_shift, 0);
        return;
    }

    /* Point to current line in output buffer */
    // linebuf = &bitmap.data[(line * bitmap.pitch)];
    linebuf = &bitmap.data[0];

    /* The TMS9918A modes: every SG-1000 line, and a Master System or Game Gear
       line drawn with R0 bit 2 clear - the video chip starts in these modes and
       the conversions of MSX games stay in them. The whole 256-byte row is
       written; the Game Gear blit only shows its 160-pixel window of it. */
    if (IS_TMS_MODE)
    {
        /* TMS9918A: R1 bit 6 enables the display */
        if (vdp.reg[1] & 0x40)
        {
            tms_render_bg(line);
            tms_render_obj(line);
        }
        else
        {
            __builtin_memset(linebuf, BACKDROP_COLOR, SMS_WIDTH);
        }
        sms_render_line(line - frame_shift, linebuf);
        return;
    }

    /* Blank line. R2 bit 0 clear blanks a Master System line only in the
       192-line mode: the 224-line mode takes its name table from R2 bits 2-3,
       and Micro Machines leaves bit 0 clear. */
    if ((!(vdp.reg[1] & 0x40)) || (((vdp.reg[2] & 1) == 0) && (IS_SMS) && !IS_224_MODE))
    {
        __builtin_memset(linebuf + (vp_hstart << 3), BACKDROP_COLOR, BMP_WIDTH);
        render_sprite_flags(line);   /* overflow still counts with the display off */
    }
    else
    {
        /* Draw background */
        render_bg(line);

        /* Draw sprites */
        render_obj(line);

        /* Blank leftmost column of display */
        if (vdp.reg[0] & 0x20)
        {
            __builtin_memset(linebuf, BACKDROP_COLOR, 8);
        }
    }

    sms_render_line(line - frame_shift, linebuf);
    // if ( line == 191) {
    //     __builtin_memset(linebuf, 0, SMS_WIDTH);
    //     for (int i = line ; i <= 192 ; i++) {
    //         sms_render_line(i, linebuf);
    //     }
    // }
}

/* Draw the Master System background */
void in_ram(render_bg_sms)(int line)
{
    int locked = 0;
    /* The name table is 28 rows tall, or 32 in the 224-line mode */
    int v_line = line + vdp.reg[9];
    if (IS_224_MODE)
        v_line &= 0xFF;
    else if (v_line >= 224)
        v_line -= 224;
    int v_row = (v_line & 7) << 3;
    int hscroll = ((vdp.reg[0] & 0x40) && (line < 0x10)) ? 0 : (0x100 - vdp.reg[8]);
    int column = vp_hstart;
    uint16 attr;
    uint16 *nt = (uint16 *)&vdp.vram[vdp.ntab + ((v_line >> 3) << 6)];
    int nt_scroll = (hscroll >> 3);
    int shift = (hscroll & 7);
    uint32 atex_mask;
    uint32 *cache_ptr;
    uint32 *linebuf_ptr = (uint32 *)&linebuf[0 - shift];
    uint8 *ctp;

    /* Draw first column (clipped) */
    if (shift)
    {
        int x, c, a;

        attr = nt[(column + nt_scroll) & 0x1F];

#ifndef LSB_FIRST
        attr = (((attr & 0xFF) << 8) | ((attr & 0xFF00) >> 8));
#endif
        a = (attr >> 7) & 0x30;

        for (x = shift; x < 8; x += 1)
        {
            ctp = getCache((attr & 0x1ff), (attr >> 9) & 3);
            c = ctp[(v_row) | (x)];
            linebuf[(0 - shift) + (x)] = ((c) | (a));
        }

        column += 1;
    }

    /* Draw a line of the background */
    for (; column < vp_hend; column += 1)
    {
        /* Stop vertical scrolling for leftmost eight columns */
        if ((vdp.reg[0] & 0x80) && (!locked) && (column >= 24))
        {
            locked = 1;
            v_row = (line & 7) << 3;
            nt = (uint16 *)&vdp.vram[((vdp.reg[2] << 10) & 0x3800) + ((line >> 3) << 6)];
        }

        /* Get name table attribute word */
        attr = nt[(column + nt_scroll) & 0x1F];

#ifndef LSB_FIRST
        attr = (((attr & 0xFF) << 8) | ((attr & 0xFF00) >> 8));
#endif
        /* Expand priority and palette bits */
        atex_mask = atex[(attr >> 11) & 3];

        /* Point to a line of pattern data in cache */
        ctp = getCache((attr & 0x1ff), (attr >> 9) & 3);
        cache_ptr = (uint32 *)&ctp[(v_row)];

        /* Copy the left half, adding the attribute bits in */
        write_dword(&linebuf_ptr[(column << 1)], read_dword(&cache_ptr[0]) | (atex_mask));

        /* Copy the right half, adding the attribute bits in */
        write_dword(&linebuf_ptr[(column << 1) | (1)], read_dword(&cache_ptr[1]) | (atex_mask));
    }

    /* Draw last column (clipped) */
    if (shift)
    {
        int x, c, a;

        char *p = &linebuf[(0 - shift) + (column << 3)];

        attr = nt[(column + nt_scroll) & 0x1F];

#ifndef LSB_FIRST
        attr = (((attr & 0xFF) << 8) | ((attr & 0xFF00) >> 8));
#endif
        a = (attr >> 7) & 0x30;

        for (x = 0; x < shift; x += 1)
        {
            ctp = getCache((attr & 0x1ff), (attr >> 9) & 3);
            c = ctp[(v_row) | (x)];
            p[x] = ((c) | (a));
        }
    }
}

/* Draw the Game Gear background */
void in_ram(render_bg_gg)(int line)
{
    /* The name table is 28 rows tall, or 32 in the 224-line mode */
    int v_line = line + vdp.reg[9];
    if (IS_224_MODE)
        v_line &= 0xFF;
    else if (v_line >= 224)
        v_line -= 224;
    int v_row = (v_line & 7) << 3;
    int hscroll = (0x100 - vdp.reg[8]);
    int column;
    uint16 attr;
    uint16 *nt = (uint16 *)&vdp.vram[vdp.ntab + ((v_line >> 3) << 6)];
    int nt_scroll = (hscroll >> 3);
    uint32 atex_mask;
    uint32 *cache_ptr;
    uint32 *linebuf_ptr = (uint32 *)&linebuf[0 - (hscroll & 7)];
    uint8_t *ctp;

    /* Draw a line of the background */
    for (column = vp_hstart; column <= vp_hend; column += 1)
    {
        /* Get name table attribute word */
        attr = nt[(column + nt_scroll) & 0x1F];

#ifndef LSB_FIRST
        attr = (((attr & 0xFF) << 8) | ((attr & 0xFF00) >> 8));
#endif
        /* Expand priority and palette bits */
        atex_mask = atex[(attr >> 11) & 3];

        /* Point to a line of pattern data in cache */
        ctp = getCache((attr & 0x1ff), (attr >> 9) & 3);
        cache_ptr = (uint32 *)&ctp[(v_row)];

        /* Copy the left half, adding the attribute bits in */
        write_dword(&linebuf_ptr[(column << 1)], read_dword(&cache_ptr[0]) | (atex_mask));

        /* Copy the right half, adding the attribute bits in */
        write_dword(&linebuf_ptr[(column << 1) | (1)], read_dword(&cache_ptr[1]) | (atex_mask));
    }
}

/* Draw sprites */
void in_ram(render_obj)(int line)
{
    int i;
    uint8_t *ctp;

    /* Sprite count for current line (8 max.) */
    int count = 0;

    /* Sprite dimensions */
    int width = 8;
    int height = (vdp.reg[1] & 0x02) ? 16 : 8;

    /* Pointer to sprite attribute table */
    uint8 *st = (uint8 *)&vdp.vram[vdp.satb];

    /* Y = 208 ends the sprite list, but not in the 224-line mode, where it is
       a line on screen */
    int end_marker = IS_224_MODE ? -1 : 208;

    /* Adjust dimensions for double size sprites */
    if (vdp.reg[1] & 0x01)
    {
        width *= 2;
        height *= 2;
    }

    /* Draw sprites in front-to-back order */
    for (i = 0; i < 64; i += 1)
    {
        /* Sprite Y position */
        int yp = st[i];

        /* End of sprite list marker? */
        if (yp == end_marker)
            return;

        /* Actual Y position is +1 */
        yp += 1;

        /* Wrap Y coordinate for sprites > 240 */
        if (yp > 240)
            yp -= 256;

        /* Check if sprite falls on current line */
        if ((line >= yp) && (line < (yp + height)))
        {
            uint8 *linebuf_ptr;

            /* Width of sprite */
            int start = 0;
            int end = width;

            /* Sprite X position */
            int xp = st[0x80 + (i << 1)];

            /* Pattern name */
            int n = st[0x81 + (i << 1)];

            /* Bump sprite count */
            count += 1;

            /* Too many sprites on this line? The ninth sets SPRITE OVERFLOW
               (status bit 6). Only on lines that are drawn: a skipped frame or
               a line outside the Game Gear window does not evaluate sprites. */
            if (count == 9) {
                vdp.status |= 0x40;
                if (vdp.limit)
                    return;
            }

            /* X position shift */
            if (vdp.reg[0] & 0x08)
                xp -= 8;

            /* Add MSB of pattern name */
            if (vdp.reg[6] & 0x04)
                n |= 0x0100;

            /* Mask LSB for 8x16 sprites */
            if (vdp.reg[1] & 0x02)
                n &= 0x01FE;

            /* Point to offset in line buffer */
            linebuf_ptr = (uint8 *)&linebuf[xp];

            /* Clip sprites on left edge */
            if (xp < 0)
            {
                start = (0 - xp);
            }

            /* Clip sprites on right edge */
            if ((xp + width) > 256)
            {
                end = (256 - xp);
            }

            /* Draw double size sprite */
            if (vdp.reg[1] & 0x01)
            {
                int x;
                /* RP2350-GBC: zoom doubles each pattern row, so the pattern
                   row is (line - yp) / 2. Upstream took the tile from the
                   unhalved line: the lower half of a zoomed 8x8 sprite came
                   from the next tile, and a zoomed 8x16 one read past its
                   64-byte cache slot. */
                const int row = (line - yp) >> 1;
                ctp = getCache((n & 0x1ff) + (row >> 3), (n >> 9) & 3);
                uint8 *cache_ptr = (uint8 *)&ctp[(row & 7) << 3];

                /* Draw sprite line */
                for (x = start; x < end; x += 1)
                {
                    /* Source pixel from cache */
                    uint8 sp = cache_ptr[(x >> 1)];

                    /* Only draw opaque sprite pixels */
                    if (sp)
                    {
                        /* Background pixel from line buffer */
                        uint8 bg = linebuf_ptr[x];

                        /* Look up result */
                        linebuf_ptr[x] = lut[(bg << 8) | (sp)];

                        /* Set sprite collision flag */
                        if (bg & 0x40)
                            vdp.status |= 0x20;
                    }
                }
            }
            else /* Regular size sprite (8x8 / 8x16) */
            {
                int x;
                ctp = getCache((n & 0x1ff) + ((line - yp) >> 3), (n >> 9) & 3);
                uint8 *cache_ptr = (uint8 *)&ctp[((line - yp) << 3) & 0x38];

                /* Draw sprite line */
                for (x = start; x < end; x += 1)
                {
                    /* Source pixel from cache */
                    uint8 sp = cache_ptr[x];

                    /* Only draw opaque sprite pixels */
                    if (sp)
                    {
                        /* Background pixel from line buffer */
                        uint8 bg = linebuf_ptr[x];

                        /* Look up result */
                        linebuf_ptr[x] = lut[(bg << 8) | (sp)];

                        /* Set sprite collision flag */
                        if (bg & 0x40)
                            vdp.status |= 0x20;
                    }
                }
            }
        }
    }
}

/* RP2350-GBC: the sprite status flags of an active line that is NOT drawn --
   a skipped frame (turbo / battery-save frame skip), a Game Gear line outside
   its window, a line with the display off. Upstream only set them while
   drawing, so the emulation took a different path whenever it did not draw:
   ZEXALL's Mode 4 check (five stacked sprites, wait for COLLISION) failed
   with frame skip, and a game testing collision behaved differently in turbo.
   Overflow: the ninth sprite on the line (also with the display off). Collision:
   two opaque sprite pixels on one spot, display on only; checked pixel by
   pixel only when two sprites' X ranges overlap, so a typical line costs the
   Y scan alone. Kept out of RAM: it is not the drawing path. */
void render_sprite_flags(int line)
{
    if (IS_TMS_MODE || line >= VDP_LINES)
        return;
    if ((vdp.status & 0x60) == 0x60)
        return;   /* both already set: nothing to learn until a status read */

    const int display = (vdp.reg[1] & 0x40) != 0;
    int width = 8;
    int height = (vdp.reg[1] & 0x02) ? 16 : 8;
    const int zoom = vdp.reg[1] & 0x01;
    if (zoom) { width *= 2; height *= 2; }
    const uint8 *st = (const uint8 *)&vdp.vram[vdp.satb];
    const int end_marker = IS_224_MODE ? -1 : 208;

    int xs[8], ns[8], ys[8], count = 0, i;
    for (i = 0; i < 64; i += 1) {
        int yp = st[i];
        if (yp == end_marker)
            break;
        yp += 1;
        if (yp > 240)
            yp -= 256;
        if (line < yp || line >= yp + height)
            continue;
        if (count == 8) {
            vdp.status |= 0x40;   /* overflow */
            break;
        }
        int xp = st[0x80 + (i << 1)];
        if (vdp.reg[0] & 0x08)
            xp -= 8;
        xs[count] = xp;
        ns[count] = st[0x81 + (i << 1)];
        ys[count] = yp;
        count++;
    }

    if (!display || (vdp.status & 0x20) || count < 2)
        return;

    /* Any two sprites whose X ranges meet on screen? */
    int overlap = 0, a, b;
    for (a = 0; a < count && !overlap; a++)
        for (b = a + 1; b < count; b++)
            if (xs[a] < xs[b] + width && xs[b] < xs[a] + width &&
                xs[a] + width > 0 && xs[b] + width > 0 && xs[a] < 256 && xs[b] < 256) {
                overlap = 1;
                break;
            }
    if (!overlap)
        return;

    /* Pixel check: one bit per screen column, set by each opaque pixel. */
    uint32 seen[8] = { 0 };
    for (a = 0; a < count; a++) {
        int n = ns[a];
        if (vdp.reg[6] & 0x04)
            n |= 0x0100;
        if (vdp.reg[1] & 0x02)
            n &= 0x01FE;
        /* The pattern row, as render_obj() draws it (zoom doubles lines) */
        const int row = zoom ? (line - ys[a]) >> 1 : line - ys[a];
        const uint8 *ctp = getCache((n & 0x1ff) + (row >> 3), 0);
        const uint8 *px = &ctp[(row & 7) << 3];
        int x;
        for (x = 0; x < width; x++) {
            const int sx = xs[a] + x;
            if (sx < 0 || sx >= 256)
                continue;
            if (!px[zoom ? (x >> 1) : x])
                continue;
            if (seen[sx >> 5] & (1u << (sx & 31))) {
                vdp.status |= 0x20;   /* collision */
                return;
            }
            seen[sx >> 5] |= 1u << (sx & 31);
        }
    }
}

/* Update pattern cache with modified tiles */

extern void sms_palette_sync(int index);
extern void sms_palette_syncGG(int index);
extern void sms_palette_syncSG(int index);

/* Update a palette entry */
void in_ram(palette_sync)(int index)
{
    // FH: Changed begin
#if 0
    int r, g, b;

    if (IS_GG)
    {
        r = ((vdp.cram[(index << 1) | 0] >> 1) & 7) << 5;
        g = ((vdp.cram[(index << 1) | 0] >> 5) & 7) << 5;
        b = ((vdp.cram[(index << 1) | 1] >> 1) & 7) << 5;
    }
    else
    {
        r = ((vdp.cram[index] >> 0) & 3) << 6;
        g = ((vdp.cram[index] >> 2) & 3) << 6;
        b = ((vdp.cram[index] >> 4) & 3) << 6;
    }
   
    bitmap.pal.color[index][0] = r;
    bitmap.pal.color[index][1] = g;
    bitmap.pal.color[index][2] = b;
  
    pixel[index] = MAKE_PIXEL(r, g, b);
#endif
    // FH: Changed end

    bitmap.pal.dirty[index] = bitmap.pal.update = 1;
    if (IS_TMS_MODE)
    {
        /* Fixed TMS9918A palette. The Master System has no CRAM colours in
           these modes either; vdp_ctrl_w() syncs the whole palette again when
           a game switches between them and Mode 4. */
        sms_palette_syncSG(index);
    }
    else if (IS_GG)
    {
        sms_palette_syncGG(index);
    }
    else
    {
        sms_palette_sync(index);
    }
}
