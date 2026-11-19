/*
 * Rockbox virtual platform (RBVP): LCD. The device scans out hw_fb, and
 * lcd_update copies finished drawing there, so partly drawn frames stay hidden.
 * The size and format are fixed per build and must match the QEMU machine.
 */
#include "system.h"
#include "lcd.h"
#include "panic.h"
#include <string.h>

#if LCD_DEPTH == 1
#define LCD_FORMAT RBVP_LCD_FMT_MONO
#elif LCD_PIXELFORMAT == VERTICAL_PACKING
#define LCD_FORMAT RBVP_LCD_FMT_GREY_VERTICAL
#elif LCD_PIXELFORMAT == HORIZONTAL_PACKING
#define LCD_FORMAT RBVP_LCD_FMT_GREY_HORIZONTAL
#elif LCD_PIXELFORMAT == VERTICAL_INTERLEAVED
#define LCD_FORMAT RBVP_LCD_FMT_GREY_INTERLEAVED
#elif LCD_PIXELFORMAT == RGB565SWAPPED
#define LCD_FORMAT RBVP_LCD_FMT_RGB565_SWAPPED
#elif LCD_PIXELFORMAT == RGB888
#define LCD_FORMAT RBVP_LCD_FMT_RGB888
#elif LCD_PIXELFORMAT == XRGB8888
#define LCD_FORMAT RBVP_LCD_FMT_XRGB8888
#else
#define LCD_FORMAT RBVP_LCD_FMT_RGB565
#endif

static fb_data hw_fb[LCD_FBHEIGHT][LCD_FBWIDTH] CACHEALIGN_ATTR;

void lcd_init_device(void)
{
    /* The screen cannot show this panic, but the UART will. */
    if(LCD_REG(RBVP_LCD_WIDTH) != LCD_WIDTH ||
       LCD_REG(RBVP_LCD_HEIGHT) != LCD_HEIGHT ||
       LCD_REG(RBVP_LCD_FORMAT) != LCD_FORMAT)
        panicf("LCD is %lux%lu format %lu, this build needs %dx%d format %d",
               (unsigned long)LCD_REG(RBVP_LCD_WIDTH),
               (unsigned long)LCD_REG(RBVP_LCD_HEIGHT),
               (unsigned long)LCD_REG(RBVP_LCD_FORMAT),
               LCD_WIDTH, LCD_HEIGHT, LCD_FORMAT);

    commit_dcache_range(hw_fb, sizeof(hw_fb));
    LCD_REG(RBVP_LCD_FB_ADDR) = RBVP_PHYS(hw_fb);
    LCD_REG(RBVP_LCD_CTRL) = RBVP_LCD_CTRL_EN;
}

#if LCD_DEPTH < 4
/* Packed pixels do not line up with rectangles, and these screens are small. */
void lcd_update_rect(int x, int y, int width, int height)
{
    (void)x;
    (void)y;
    (void)width;
    (void)height;

    memcpy(hw_fb, FBADDR(0, 0), sizeof(hw_fb));
    commit_dcache_range(hw_fb, sizeof(hw_fb));
}

/* Shutdown turns the contrast down on these screens; this one has no such control. */
void lcd_set_contrast(int val)
{
    (void)val;
}

/* Set a pixel directly on the screen. Level 0 is white, 3 is black. */
static void put_pixel(int x, int y, unsigned level)
{
    if(x >= LCD_WIDTH || y >= LCD_HEIGHT)
        return;

#if LCD_DEPTH == 1
    fb_data *p = &hw_fb[y >> 3][x];
    unsigned mask = 1u << (y & 7);
    *p = level ? (*p | mask) : (*p & ~mask);
#elif LCD_PIXELFORMAT == VERTICAL_PACKING
    fb_data *p = &hw_fb[y >> 2][x];
    unsigned shift = (y & 3) * 2;
    *p = (*p & ~(3u << shift)) | (level << shift);
#elif LCD_PIXELFORMAT == HORIZONTAL_PACKING
    fb_data *p = &hw_fb[y][x >> 2];
    unsigned shift = (3 - (x & 3)) * 2;
    *p = (*p & ~(3u << shift)) | (level << shift);
#else /* VERTICAL_INTERLEAVED */
    fb_data *p = &hw_fb[y >> 3][x];
    unsigned shift = y & 7;
    *p = (*p & ~(0x0101u << shift)) |
         (((level & 1) | ((level >> 1) << 8)) << shift);
#endif
}

/* Performance functions for the grey library and for plugins that draw into
 * their own buffer. They work in 8-pixel units along the packing direction. */
#if LCD_PIXELFORMAT == HORIZONTAL_PACKING
void lcd_blit_mono(const unsigned char *data, int bx, int y, int bwidth,
                   int height, int stride)
{
    for(int row = 0; row < height; row++, data += stride)
        for(int b = 0; b < bwidth; b++)
            for(int i = 0; i < 8; i++)
                put_pixel((bx + b) * 8 + i, y + row,
                          (data[b] & (0x80 >> i)) ? 3 : 0);

    commit_dcache_range(hw_fb, sizeof(hw_fb));
}

void lcd_blit_grey_phase(unsigned char *values, unsigned char *phases,
                         int bx, int y, int bwidth, int height, int stride)
{
    for(int row = 0; row < height; row++, values += stride, phases += stride)
    {
        for(int i = 0; i < bwidth * 8; i++)
        {
            /* The top bit of the phase set means bright for this frame. */
            put_pixel(bx * 8 + i, y + row, (phases[i] & 0x80) ? 0 : 3);
            phases[i] = (phases[i] & 0x7f) + values[i];
        }
    }

    commit_dcache_range(hw_fb, sizeof(hw_fb));
}
#else /* vertical */
void lcd_blit_mono(const unsigned char *data, int x, int by, int width,
                   int bheight, int stride)
{
    for(int row = 0; row < bheight; row++, data += stride)
        for(int col = 0; col < width; col++)
            for(int i = 0; i < 8; i++)
                put_pixel(x + col, (by + row) * 8 + i,
                          (data[col] & (1u << i)) ? 3 : 0);

    commit_dcache_range(hw_fb, sizeof(hw_fb));
}

/* A block is 8 pixels of a column, or 4 where the format packs them that way. */
#if (LCD_DEPTH == 1) || (LCD_PIXELFORMAT == VERTICAL_INTERLEAVED)
#define GREY_BLOCK 8
#else
#define GREY_BLOCK 4
#endif

void lcd_blit_grey_phase(unsigned char *values, unsigned char *phases,
                         int x, int by, int width, int bheight, int stride)
{
    stride *= GREY_BLOCK;

    for(int row = 0; row < bheight; row++, values += stride, phases += stride)
    {
        for(int col = 0; col < width; col++)
        {
            for(int i = 0; i < GREY_BLOCK; i++)
            {
                int n = col * GREY_BLOCK + i;

                /* The grey library stores each block bottom row first. The top
                 * bit of the phase set means bright for this frame. */
                put_pixel(x + col, (by + row) * GREY_BLOCK + GREY_BLOCK - 1 - i,
                          (phases[n] & 0x80) ? 0 : 3);
                phases[n] = (phases[n] & 0x7f) + values[n];
            }
        }
    }

    commit_dcache_range(hw_fb, sizeof(hw_fb));
}
#endif /* LCD_PIXELFORMAT */

#else /* LCD_DEPTH >= 4 */
void lcd_update_rect(int x, int y, int width, int height)
{
    if(x < 0)
    {
        width += x;
        x = 0;
    }
    if(y < 0)
    {
        height += y;
        y = 0;
    }
    if(width > LCD_WIDTH - x)
        width = LCD_WIDTH - x;
    if(height > LCD_HEIGHT - y)
        height = LCD_HEIGHT - y;
    if(width <= 0 || height <= 0)
        return;

    for(int row = y; row < y + height; row++)
    {
        memcpy(&hw_fb[row][x], FBADDR(x, row), width * sizeof(fb_data));
        commit_dcache_range(&hw_fb[row][x], width * sizeof(fb_data));
    }
}
#endif /* LCD_DEPTH */

void lcd_update(void)
{
    lcd_update_rect(0, 0, LCD_WIDTH, LCD_HEIGHT);
}
