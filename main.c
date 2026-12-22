#include "stm32f10x.h"
#include <stdint.h>
#include "font8x16.h"
#include "ff.h"
#include "diskio.h"

/* PagePal - EEE212 e-book reader (STM32F103C8 Blue Pill, 72 MHz)
   Files: this file + ff.c (FatFs R0.16), font8x16.h, ff.h, ffconf.h, diskio.h
   Display ST7796S : CS PA4, RST PA2, DC PA3, SCK PA5, MOSI PA7 (SPI1), LED PA1 (TIM2_CH2 PWM)
   Touch XPT2046   : T_CLK PB13, T_DIN PB15, T_DO PB14 (SPI2), T_CS PB12, T_IRQ PB10 (EXTI10)
   microSD         : SD_CS PB11, shares SPI2 with touch
   Buttons         : NEXT PB0 (EXTI0), PREV PB5 (EXTI5), to GND, internal pull-up
   Test pin        : PB8 HIGH while a page is drawn (oscilloscope) */

#define LCD_W 320                /* portrait */
#define LCD_H 480

#define SPI1_BR    1             /* 0: 36 MHz, 1: 18 MHz, 2: 9 MHz. Increase if the image is corrupted */
#define LCD_INVERT 0             /* set to 1 if white shows as black */
#define LCD_BGR    1             /* set to 0 if red and blue are swapped */

/* page layout */
#define BAR_H      24
#define TEXT_X     8
#define TEXT_Y     BAR_H
#define COLS       38
#define ROWS       27
#define FOOT_Y     (TEXT_Y + ROWS * FONT_H)      /* 456 */

/* RGB565 colours */
#define BLACK   0x0000
#define WHITE   0xFFFF
#define RED     0xF800
#define GREEN   0x07E0
#define BLUE    0x001F
#define YELLOW  0xFFE0
#define DGRAY   0x4208
#define LGRAY   0xC618
#define PAPER   0xFFDE           /* off-white, like paper */
#define NIGHT_FG 0xD69A          /* night mode text colour: light grey */
#define NIGHT_BG 0x0841          /* night mode background: almost black */

static uint16_t txt_fg = BLACK;  /* text colours (change in night mode) */
static uint16_t txt_bg = PAPER;
static uint8_t  night  = 0;

/* menu screens also turn dark in night mode */
#define UI_BG   (night ? NIGHT_BG : WHITE)
#define UI_FG   (night ? NIGHT_FG : BLACK)
#define UI_SUB  (night ? LGRAY : DGRAY)

static void apply_night(uint8_t on) {
    night  = on ? 1U : 0U;
    txt_fg = night ? NIGHT_FG : BLACK;
    txt_bg = night ? NIGHT_BG : PAPER;
}

/* ------------------------------------------------------------------ pin macros */
#define CS_LOW()    (GPIOA->BRR  = (1U << 4))
#define CS_HIGH()   (GPIOA->BSRR = (1U << 4))
#define DC_CMD()    (GPIOA->BRR  = (1U << 3))
#define DC_DATA()   (GPIOA->BSRR = (1U << 3))
#define RST_LOW()   (GPIOA->BRR  = (1U << 2))
#define RST_HIGH()  (GPIOA->BSRR = (1U << 2))
#define BL_ON()     (GPIOA->BSRR = (1U << 1))
#define TEST_HIGH() (GPIOB->BSRR = (1U << 8))
#define TEST_LOW()  (GPIOB->BRR  = (1U << 8))

/* ------------------------------------------------------------------ time */
volatile uint32_t ms_ticks = 0;

void SysTick_Handler(void) {
    ms_ticks++;
}

static void delay_ms(uint32_t ms) {
    uint32_t start = ms_ticks;
    while ((ms_ticks - start) < ms) { }
}

/* ------------------------------------------------------------------ clock */
static uint32_t clock_init(void) {
    uint32_t t = 100000;
    if ((RCC->CFGR & 0xCU) == 0x8U) return 72000000U;   /* SystemInit already switched to PLL */

    RCC->CR |= (1U << 16);                               /* HSEON */
    while (!(RCC->CR & (1U << 17)) && --t) { }           /* wait for HSERDY */
    if (t == 0) return 8000000U;                         /* no HSE -> stay on 8 MHz HSI */

    FLASH->ACR = 0x12;                                   /* prefetch, 2 wait states */
    RCC->CFGR = (RCC->CFGR & ~((0xFU << 18) | (1U << 17) | (1U << 16) | (7U << 8)))
              | (1U << 16)                               /* PLLSRC = HSE */
              | (7U << 18)                               /* PLLMUL = x9 */
              | (4U << 8);                               /* APB1 = HCLK / 2 */
    RCC->CR |= (1U << 24);                               /* PLLON */
    while (!(RCC->CR & (1U << 25))) { }                  /* PLLRDY */
    RCC->CFGR = (RCC->CFGR & ~3U) | 2U;                  /* SW = PLL */
    while ((RCC->CFGR & 0xCU) != 0x8U) { }
    return 72000000U;
}

static void systick_init(uint32_t sysclk) {
    SysTick->LOAD = sysclk / 1000U - 1U;                 /* 1 ms */
    SysTick->VAL  = 0;
    SysTick->CTRL = 7;                                   /* CLKSOURCE = HCLK, TICKINT, ENABLE */
}

/* ------------------------------------------------------------------ GPIO */
static void gpio_init(void) {
    RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPBEN | RCC_APB2ENR_IOPCEN
                  | RCC_APB2ENR_AFIOEN | RCC_APB2ENR_SPI1EN;

    GPIOA->CRL = 0xB4B333B4U;            /* PA1 = B: AF push-pull 50 MHz (TIM2_CH2) */

    RCC->APB1ENR |= RCC_APB1ENR_SPI2EN;
    GPIOB->CRH = (GPIOB->CRH & 0x000000F0U) | 0xB8B33803U;
    GPIOB->BSRR = (1U << 10) | (1U << 11) | (1U << 12) | (1U << 14);   /* pull-ups on, both CS HIGH */
    GPIOB->CRL = (GPIOB->CRL & ~0x00F0000FU) | 0x00800008U;     /* PB0, PB5 input pull-up/down */
    GPIOB->BSRR = (1U << 0) | (1U << 5);                        /* ODR = 1 -> pull-UP */
    GPIOC->CRH = (GPIOC->CRH & ~(0xFU << 20)) | (0x2U << 20);   /* PC13 output 2 MHz */

    CS_HIGH();
    DC_DATA();
    RST_HIGH();
    TEST_LOW();
    GPIOC->BSRR = (1U << 13);                                    /* PC13 LED off (active LOW) */
}

/* ------------------------------------------------------------------ SPI1 */
static void spi1_init(void) {
    SPI1->CR1 = SPI_CR1_MSTR | SPI_CR1_SSM | SPI_CR1_SSI | (SPI1_BR << 3);
    SPI1->CR1 |= SPI_CR1_SPE;
}

static void spi1_write(uint8_t b) {
    while (!(SPI1->SR & SPI_SR_TXE)) { }                 /* wait for empty TX buffer */
    SPI1->DR = b;
}

static void spi1_wait(void) {                            /* wait until the last byte is fully sent */
    while (!(SPI1->SR & SPI_SR_TXE)) { }
    while (SPI1->SR & SPI_SR_BSY) { }
}

static void spi1_16bit(uint8_t on) {
    spi1_wait();
    SPI1->CR1 &= ~SPI_CR1_SPE;
    if (on) SPI1->CR1 |= SPI_CR1_DFF;
    else    SPI1->CR1 &= ~SPI_CR1_DFF;
    SPI1->CR1 |= SPI_CR1_SPE;
}

static void spi1_write16(uint16_t v) {
    while (!(SPI1->SR & SPI_SR_TXE)) { }
    SPI1->DR = v;
}

/* ------------------------------------------------------------------ ST7796S */
static void lcd_cmd(uint8_t c) {                         /* send command, CS stays LOW */
    spi1_wait();
    CS_LOW();
    DC_CMD();
    spi1_write(c);
    spi1_wait();
    DC_DATA();                                           /* following bytes are data */
}

static void lcd_end(void) {
    spi1_wait();
    CS_HIGH();
}

static void lcd_cmd_data(uint8_t c, const uint8_t *d, uint8_t n) {
    uint8_t i;
    lcd_cmd(c);
    for (i = 0; i < n; i++) spi1_write(d[i]);
    lcd_end();
}

static void lcd_init(void) {
    static const uint8_t e8[]   = {0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33};
    static const uint8_t b6[]   = {0x80, 0x02, 0x3B};
    static const uint8_t gp[]   = {0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F,
                                   0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B};
    static const uint8_t gn[]   = {0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B,
                                   0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B};
    uint8_t v;

    RST_HIGH(); delay_ms(5);
    RST_LOW();  delay_ms(20);                            /* hardware reset */
    RST_HIGH(); delay_ms(150);

    lcd_cmd(0x01); lcd_end(); delay_ms(150);             /* software reset */
    lcd_cmd(0x11); lcd_end(); delay_ms(150);             /* sleep out */

    v = 0xC3; lcd_cmd_data(0xF0, &v, 1);                 /* enable command set 2 */
    v = 0x96; lcd_cmd_data(0xF0, &v, 1);
    v = 0x40 | (LCD_BGR ? 0x08 : 0x00);                  /* MADCTL: MX=1 portrait, BGR */
    lcd_cmd_data(0x36, &v, 1);
    v = 0x55; lcd_cmd_data(0x3A, &v, 1);                 /* 16 bit/pixel (RGB565) */
    v = 0x01; lcd_cmd_data(0xB4, &v, 1);                 /* 1-dot inversion */
    lcd_cmd_data(0xB6, b6, 3);                           /* display function control */
    lcd_cmd_data(0xE8, e8, 8);
    v = 0x06; lcd_cmd_data(0xC1, &v, 1);                 /* power control 2 */
    v = 0xA7; lcd_cmd_data(0xC2, &v, 1);                 /* power control 3 */
    v = 0x18; lcd_cmd_data(0xC5, &v, 1);                 /* VCOM */
    delay_ms(120);
    lcd_cmd_data(0xE0, gp, 14);                          /* positive gamma */
    lcd_cmd_data(0xE1, gn, 14);                          /* negative gamma */
    delay_ms(120);
    v = 0x3C; lcd_cmd_data(0xF0, &v, 1);                 /* disable command set 2 */
    v = 0x69; lcd_cmd_data(0xF0, &v, 1);
    delay_ms(120);
    lcd_cmd(LCD_INVERT ? 0x21 : 0x20); lcd_end();        /* colour inversion on / off */
    lcd_cmd(0x29); lcd_end();                            /* display on */
    delay_ms(20);
}

/* select window x0..x1, y0..y1 and start RAM write (CS stays LOW) */
static void lcd_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    lcd_cmd(0x2A);                                       /* column address */
    spi1_write(x0 >> 8); spi1_write(x0 & 0xFF);
    spi1_write(x1 >> 8); spi1_write(x1 & 0xFF);
    lcd_cmd(0x2B);                                       /* row address */
    spi1_write(y0 >> 8); spi1_write(y0 & 0xFF);
    spi1_write(y1 >> 8); spi1_write(y1 & 0xFF);
    lcd_cmd(0x2C);                                       /* memory write */
}

static void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    uint32_t n = (uint32_t)w * h;
    lcd_window(x, y, x + w - 1, y + h - 1);
    spi1_16bit(1);
    while (n--) spi1_write16(color);
    spi1_16bit(0);
    lcd_end();
}

static void lcd_fill(uint16_t color) {
    TEST_HIGH();
    lcd_fill_rect(0, 0, LCD_W, LCD_H, color);
    TEST_LOW();
}

/* ------------------------------------------------------------------ text */
static void lcd_char(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg) {
    const uint8_t *g;
    uint8_t row, bits, col;
    uint8_t c8 = (uint8_t)c;

    if (c8 < FONT_FIRST || c8 > FONT_LAST) c8 = '?';
    g = font8x16[c8 - FONT_FIRST];

    lcd_window(x, y, x + FONT_W - 1, y + FONT_H - 1);
    spi1_16bit(1);
    for (row = 0; row < FONT_H; row++) {
        bits = g[row];
        for (col = 0; col < FONT_W; col++) {
            uint16_t color = (bits & 0x80) ? fg : bg;   /* bit7 = leftmost pixel */
            spi1_write16(color);
            bits <<= 1;
        }
    }
    spi1_16bit(0);
    lcd_end();
}

/* draw text left to right; returns the x where it ends */
static uint16_t lcd_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg) {
    while (*s) {
        lcd_char(x, y, *s++, fg, bg);
        x += FONT_W;
    }
    return x;
}

/* number to string; returns the length */
static uint8_t u32_to_str(uint32_t v, char *out) {
    char tmp[10];
    uint8_t n = 0, i;
    do { tmp[n++] = (char)('0' + v % 10U); v /= 10U; } while (v);
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];      /* reverse */
    out[n] = 0;
    return n;
}

static uint16_t lcd_num(uint16_t x, uint16_t y, uint32_t v, uint8_t width, uint16_t fg, uint16_t bg) {
    char num[11];
    uint8_t n = u32_to_str(v, num);
    while (n < width) { lcd_char(x, y, ' ', fg, bg); x += FONT_W; width--; }   /* right align */
    return lcd_text(x, y, num, fg, bg);
}

/* library icon: 3 book spines + shelf, 24 x 22 */
static void draw_books_icon(uint16_t x0, uint16_t y0, uint16_t color) {
    lcd_fill_rect(x0 + 2,  y0 + 5, 5, 14, color);
    lcd_fill_rect(x0 + 9,  y0 + 8, 5, 11, color);
    lcd_fill_rect(x0 + 16, y0 + 3, 5, 16, color);
    lcd_fill_rect(x0,      y0 + 19, 24, 2, color);
}

/* ------------------------------------------------------------------ page layout */
/* status bar: icon (40x24) | book name | "page / total" | "percent%" (right aligned) */
static void draw_status_bar(const char *name, uint32_t page, uint32_t total) {
    char buf[24];
    char num[11];
    uint8_t n = 0, i, k;
    uint32_t pct = (total != 0U) ? (page * 100U) / total : 0U;

    lcd_fill_rect(0, 0, LCD_W, BAR_H, DGRAY);
    draw_books_icon(8, 1, WHITE);                        /* library icon (SYS-008) */
    lcd_fill_rect(40,  0, 1, BAR_H, LGRAY);              /* icon area separator */

    lcd_text(48, 4, name, WHITE, DGRAY);

    /* build "37 / 160  23%" in buf */
    k = u32_to_str(page, num);  for (i = 0; i < k; i++) buf[n++] = num[i];
    buf[n++] = ' '; buf[n++] = '/'; buf[n++] = ' ';
    k = u32_to_str(total, num); for (i = 0; i < k; i++) buf[n++] = num[i];
    buf[n++] = ' '; buf[n++] = ' ';
    k = u32_to_str(pct, num);   for (i = 0; i < k; i++) buf[n++] = num[i];
    buf[n++] = '%';
    buf[n] = 0;
    lcd_text(LCD_W - 8 - n * FONT_W, 4, buf, WHITE, DGRAY);
}

/* ------------------------------------------------------------------ book file (SD) */
static FATFS    fs;                          /* FAT32 volume */
static FIL      bf;                          /* open book file */
static uint32_t bk_size = 0;                 /* file size (bytes) */
static uint8_t  bk_buf[1024];                /* read buffer */
static uint32_t bk_base = 0;                 /* file offset of the buffer */
static uint8_t  bk_valid = 0;

static char     cur_name[13];                /* open book name (8.3) */

static uint8_t bk_fill(uint32_t base) {      /* read 1 KB of the book at base */
    UINT br;
    return f_lseek(&bf, base) == FR_OK &&
           f_read(&bf, bk_buf, sizeof(bk_buf), &br) == FR_OK && br != 0U;
}

static int16_t src_byte(uint32_t p) {
    if (p >= bk_size) return -1;
    if (!bk_valid || p < bk_base || p >= bk_base + sizeof(bk_buf)) {
        bk_base = p & ~(uint32_t)(sizeof(bk_buf) - 1U);
        bk_valid = bk_fill(bk_base);
        if (!bk_valid) {                     /* read error: FatFs locks the file, so reopen it and retry */
            (void)f_close(&bf);
            if (f_open(&bf, cur_name, FA_READ) == FR_OK) bk_valid = bk_fill(bk_base);
        }
        if (!bk_valid) return -1;
    }
    return bk_buf[p - bk_base];
}

/* ------------------------------------------------------------------ pagination engine */
#define MAX_PAGES 1000

static char     lines[ROWS][COLS + 1];       /* the 27 lines of the shown page */
static uint32_t page_start[MAX_PAGES];       /* start offset of every page in the text */
static uint16_t total_pages = 0;
static uint16_t cur_page = 0;                /* starts at 0, shown as +1 */

static uint8_t is_break(int16_t c) {         /* characters that end a word */
    return (c < 0) || (c == ' ') || (c == '\t') || (c == '\n');
}

/* next character at p; UTF-8 curly quotes and dashes become ASCII (n = bytes used) */
static int16_t src_char(uint32_t p, uint8_t *n) {
    int16_t c = src_byte(p);
    *n = 1;
    if (c == 0xE2 && src_byte(p + 1) == 0x80) {
        switch (src_byte(p + 2)) {
        case 0x98: case 0x99: *n = 3; return '\'';   /* ‘ ’ */
        case 0x9C: case 0x9D: *n = 3; return '"';    /* “ ” */
        case 0x93: case 0x94: *n = 3; return '-';    /* – — */
        default: break;
        }
    }
    return c;
}

/* length of the word at p ('\r' not counted), at most COLS + 1 */
static uint8_t word_len(uint32_t p) {
    uint8_t n = 0, k;
    int16_t c;
    while (n <= COLS) {
        c = src_char(p, &k);
        p += k;
        if (is_break(c)) break;
        if (c != '\r') n++;
    }
    return n;
}

static uint32_t eat_newline(uint32_t p) {
    while (src_byte(p) == '\r') p++;
    if (src_byte(p) == '\n') p++;
    return p;
}

/* lay out one page starting at offset p into out[][], return the next page offset */
static uint32_t layout_page(uint32_t p, char out[ROWS][COLS + 1]) {
    uint8_t row, col, i, len, k;
    uint8_t skip_spaces = 0;                 /* skip leading spaces after an automatic wrap */
    int16_t c = 0;

    for (row = 0; row < ROWS; row++) {
        col = 0;
        while (1) {
            c = src_byte(p);
            if (c < 0) break;                                    /* end of text */
            if (c == '\r') { p++; continue; }                    /* \r is ignored */
            if (c == '\n') { p++; skip_spaces = 0; break; }      /* new line */

            if (c == ' ' || c == '\t') {
                p++;
                if (skip_spaces) continue;
                len = (c == '\t') ? 4U : 1U;                     /* tab = 4 spaces */
                if (col + len > COLS) len = COLS - col;
                for (i = 0; i < len; i++) out[row][col++] = ' ';
                if (col >= COLS) { skip_spaces = 1; p = eat_newline(p); break; }
                continue;
            }

            len = word_len(p);
            if (col > 0 && col + len > COLS) break;

            /* copy the word (if longer than a line, what fits; the rest goes to the next line) */
            while (col < COLS) {
                c = src_char(p, &k);
                if (is_break(c)) break;
                p += k;
                if (c == '\r') continue;
                out[row][col++] = (c >= 0x20 && c <= 0x7E) ? (char)c : '?';
            }
            skip_spaces = 0;
            if (col >= COLS) { skip_spaces = 1; p = eat_newline(p); break; }
        }
        out[row][col] = 0;
        if (c < 0) {                                             /* clear the remaining lines */
            for (row++; row < ROWS; row++) out[row][0] = 0;
            break;
        }
    }
    return p;
}

/* progress bar (screen 4) */
#define PB_X  40
#define PB_Y  250
#define PB_W  240
#define PB_H  20
static void index_progress(uint32_t done, uint32_t total) {
    uint32_t pct = (total != 0U) ? (done * 100U) / total : 100U;
    uint16_t w;
    if (pct > 100U) pct = 100U;
    w = (uint16_t)(pct * (PB_W - 4U) / 100U);
    if (w) lcd_fill_rect(PB_X + 2, PB_Y + 2, w, PB_H - 4, BLUE);
    lcd_num(LCD_W / 2 - 16, PB_Y + 32, pct, 3, UI_FG, UI_BG);
    lcd_text(LCD_W / 2 + 8, PB_Y + 32, " %", UI_FG, UI_BG);
}

/* lay out the whole text once to find each page start (no drawing) */
static void build_page_index(void) {
    uint32_t p = 0;
    total_pages = 0;
    if (src_byte(0) == 0xEF && src_byte(1) == 0xBB && src_byte(2) == 0xBF) p = 3;   /* skip UTF-8 BOM */
    do {
        page_start[total_pages++] = p;
        p = layout_page(p, lines);
        if ((total_pages & 7U) == 0U) index_progress(p, bk_size);   /* every 8 pages */
    } while (p < bk_size && total_pages < MAX_PAGES);
    index_progress(bk_size, bk_size);
}

/* ------------------------------------------------------------------ fast line drawing */
static void draw_text_line(uint8_t row, const char *s) {
    const uint8_t *g[COLS];
    uint8_t col, r, bits, k;
    uint16_t y = TEXT_Y + row * FONT_H;

    for (col = 0; col < COLS; col++) {                   /* glyph address of each column */
        uint8_t c = (*s) ? (uint8_t)*s++ : ' ';
        if (c < FONT_FIRST || c > FONT_LAST) c = '?';
        g[col] = font8x16[c - FONT_FIRST];
    }

    lcd_window(TEXT_X, y, TEXT_X + COLS * FONT_W - 1, y + FONT_H - 1);
    spi1_16bit(1);
    for (r = 0; r < FONT_H; r++) {
        for (col = 0; col < COLS; col++) {
            bits = g[col][r];
            for (k = 0; k < 8; k++) {
                spi1_write16((bits & 0x80) ? txt_fg : txt_bg);
                bits <<= 1;
            }
        }
    }
    spi1_16bit(0);
    lcd_end();
}

/* bottom row: progress bar. Touching it jumps to that page. */
#define PBAR_X  8
#define PBAR_W  304
#define PBAR_Y  (FOOT_Y + 9)
#define PBAR_H  6

static void draw_footer(uint32_t turn_ms) {
    uint16_t w;
    (void)turn_ms;                               /* turn time is measured on PB8 now */
    lcd_fill_rect(0, FOOT_Y, LCD_W, LCD_H - FOOT_Y, LGRAY);
    lcd_fill_rect(PBAR_X, PBAR_Y, PBAR_W, PBAR_H, WHITE);
    w = (total_pages != 0U) ? (uint16_t)(((uint32_t)(cur_page + 1U) * PBAR_W) / total_pages) : 0U;
    if (w) lcd_fill_rect(PBAR_X, PBAR_Y, w, PBAR_H, DGRAY);
    lcd_fill_rect(PBAR_X + (w > 3U ? w - 3U : 0U), FOOT_Y + 5, 6, 14, BLUE);   /* slider */
}

static void draw_page(uint16_t n) {
    uint8_t r;
    layout_page(page_start[n], lines);
    draw_status_bar(cur_name, n + 1U, total_pages);
    for (r = 0; r < ROWS; r++) draw_text_line(r, lines[r]);
}

/* ------------------------------------------------------------------ buttons (EXTI) */
static volatile uint8_t  btn_flag[2] = {0, 0};   /* interrupt arrived, main loop will check */
static volatile uint32_t btn_time[2] = {0, 0};   /* time of the interrupt (ms) */

void EXTI0_IRQHandler(void) {                    /* PB0 = NEXT */
    EXTI->PR = (1U << 0);                        /* clear pending flag by writing 1 */
    if (!btn_flag[0]) { btn_flag[0] = 1; btn_time[0] = ms_ticks; TEST_HIGH(); }
}

void EXTI9_5_IRQHandler(void) {                  /* PB5 = PREV (EXTI5..9 share one vector) */
    if (!(EXTI->PR & (1U << 5))) return;
    EXTI->PR = (1U << 5);
    if (!btn_flag[1]) { btn_flag[1] = 1; btn_time[1] = ms_ticks; TEST_HIGH(); }
}

static void buttons_init(void) {
    AFIO->EXTICR[0] = (AFIO->EXTICR[0] & ~0x000FU) | 0x0001U;   /* EXTI0 <- PB0 (bits 3:0) */
    AFIO->EXTICR[1] = (AFIO->EXTICR[1] & ~0x00F0U) | 0x0010U;   /* EXTI5 <- PB5 (bits 7:4) */
    EXTI->FTSR |= (1U << 0) | (1U << 5);                    /* falling edge (LOW when pressed) */
    EXTI->RTSR &= ~((1U << 0) | (1U << 5));
    EXTI->PR    = (1U << 0) | (1U << 5);                    /* clear old flags */
    EXTI->IMR  |= (1U << 0) | (1U << 5);                    /* enable interrupts */
    NVIC_EnableIRQ(EXTI0_IRQn);
    NVIC_EnableIRQ(EXTI9_5_IRQn);
}

/* ------------------------------------------------------------------ backlight PWM (TIM2_CH2) */
static uint8_t bl_level = 5;                     /* 1..5 -> 20..100 % */

static void pwm_init(void) {
    RCC->APB1ENR |= RCC_APB1ENR_TIM2EN;
    TIM2->PSC   = 71;                            /* 72 MHz / 72 = 1 MHz */
    TIM2->ARR   = 99;                            /* 100 ticks -> 10 kHz PWM */
    TIM2->CCR2  = 100;
    TIM2->CCMR1 = (TIM2->CCMR1 & ~(0xFFU << 8))
                | (6U << 12)                     /* OC2M = 110: PWM mode 1 */
                | (1U << 11);                    /* OC2PE: CCR2 updates at the end of the period */
    TIM2->CCER |= (1U << 4);                     /* CC2E: channel 2 output on */
    TIM2->CR1   = (1U << 7);                     /* ARPE */
    TIM2->EGR   = 1;                             /* UG: load PSC/ARR now */
    TIM2->CR1  |= 1;                             /* CEN: start counter */
}

static void set_brightness(uint8_t level) {      /* level 1..5 */
    if (level < 1U) level = 1U;
    if (level > 5U) level = 5U;
    bl_level = level;
    TIM2->CCR2 = (uint32_t)level * 20U;          /* duty = CCR2 / (ARR + 1) = level * 20 % */
}

#define BAR_BOX_X  20
#define BAR_BOX_Y  200
#define BAR_BOX_W  280
#define BAR_BOX_H  150
#define SEG_X0     45
#define SEG_STEP   48
#define SEG_Y      250
#define SEG_W      38
#define SEG_H      30
#define NB_X       70            /* "NIGHT MODE" button */
#define NB_Y       300
#define NB_W       180
#define NB_H       34

static void draw_brightness_bar(void) {
    char num[4];
    uint8_t i;
    uint16_t x;
    lcd_fill_rect(BAR_BOX_X, BAR_BOX_Y, BAR_BOX_W, BAR_BOX_H, DGRAY);
    x = lcd_text(BAR_BOX_X + 16, BAR_BOX_Y + 12, "BRIGHTNESS  ", WHITE, DGRAY);
    u32_to_str((uint32_t)bl_level * 20U, num);
    x = lcd_text(x, BAR_BOX_Y + 12, num, WHITE, DGRAY);
    lcd_text(x, BAR_BOX_Y + 12, "%  ", WHITE, DGRAY);
    for (i = 0; i < 5; i++) {
        lcd_fill_rect(SEG_X0 + i * SEG_STEP, SEG_Y, SEG_W, SEG_H,
                      (i < bl_level) ? YELLOW : LGRAY);
    }
    lcd_fill_rect(NB_X, NB_Y, NB_W, NB_H, night ? YELLOW : LGRAY);
    lcd_text(NB_X + 18, NB_Y + 9, night ? "NIGHT MODE: ON " : "NIGHT MODE: OFF", BLACK, night ? YELLOW : LGRAY);
}

/* ------------------------------------------------------------------ SPI2 + XPT2046 touch */
#define T_CS_LOW()   (GPIOB->BRR  = (1U << 12))
#define T_CS_HIGH()  (GPIOB->BSRR = (1U << 12))
#define T_IRQ_LOW()  (!(GPIOB->IDR & (1U << 10)))     /* is it touched */

#define TP_CMD_X   0xD0
#define TP_CMD_Y   0x90
#define TP_CMD_Z1  0xB0
#define TP_Z_MIN   100                                /* below this Z1 there is no touch */

static volatile uint8_t touch_flag = 0;
static volatile uint32_t touch_time = 0;         /* time of the T_IRQ interrupt */

void EXTI15_10_IRQHandler(void) {
    if (EXTI->PR & (1U << 10)) {
        EXTI->PR = (1U << 10);
        if (!touch_flag) touch_time = ms_ticks;       /* time the touch started (for the 500 ms check) */
        touch_flag = 1;
    }
}

static void spi2_init(void) {
    SPI2->CR1 = SPI_CR1_MSTR | SPI_CR1_SSM | SPI_CR1_SSI | (3U << 3);   /* 36 MHz / 16 */
    SPI2->CR1 |= SPI_CR1_SPE;
}

static uint8_t spi2_xfer(uint8_t b) {                 /* send one byte, receive one byte */
    while (!(SPI2->SR & SPI_SR_TXE)) { }
    SPI2->DR = b;
    while (!(SPI2->SR & SPI_SR_RXNE)) { }
    return (uint8_t)SPI2->DR;
}

/* ------------------------------------------------------------------ microSD driver (SPI mode, SPI2) */
#define SD_CS_LOW()      (GPIOB->BRR  = (1U << 11))
#define SD_CS_HIGH()     (GPIOB->BSRR = (1U << 11))

#define SPI2_BR_TOUCH    3U       /* 36 MHz / 16  = 2.25 MHz (XPT2046 <= 2.5 MHz) */
#define SPI2_BR_SD_INIT  7U       /* 36 MHz / 256 = 140 kHz  (init <= 400 kHz) */
#define SPI2_BR_SD_FAST  2U       /* 36 MHz / 8   = 4.5 MHz  (safe with long / spliced wires) */

#define SD_NONE  0
#define SD_V1    1                /* old SD (<= 2 GB), byte addressed */
#define SD_V2    2                /* SD v2 standard capacity */
#define SD_HC    3                /* SDHC/SDXC, block (512 B) addressed */

static uint8_t sd_type = SD_NONE;

static void spi2_speed(uint8_t br) {
    if (((SPI2->CR1 >> 3) & 7U) == br) return;
    while (SPI2->SR & SPI_SR_BSY) { }
    SPI2->CR1 &= ~SPI_CR1_SPE;                   /* BR can only change while SPE = 0 */
    SPI2->CR1 = (SPI2->CR1 & ~(7U << 3)) | ((uint32_t)br << 3);
    SPI2->CR1 |= SPI_CR1_SPE;
}

static uint8_t sd_wait_ready(uint32_t ms) {      /* card holds MISO at 0 while busy, 0xFF when ready */
    uint32_t t = ms_ticks;
    do {
        if (spi2_xfer(0xFF) == 0xFF) return 1;
    } while ((ms_ticks - t) < ms);
    return 0;
}

static void sd_deselect(void) {
    SD_CS_HIGH();
    spi2_xfer(0xFF);                             /* one more byte: card releases MISO (shared bus) */
}

static uint8_t sd_select(void) {
    SD_CS_LOW();
    spi2_xfer(0xFF);
    if (sd_wait_ready(500)) return 1;
    sd_deselect();
    return 0;
}

static uint8_t sd_cmd(uint8_t cmd, uint32_t arg) {
    uint8_t r, n, crc = 0x01;
    if (cmd & 0x80) {
        cmd &= 0x7F;
        r = sd_cmd(55, 0);
        if (r > 1) return r;
    }
    sd_deselect();
    if (!sd_select()) return 0xFF;

    spi2_xfer(0x40 | cmd);                       /* 01 + 6-bit command index */
    spi2_xfer((uint8_t)(arg >> 24));
    spi2_xfer((uint8_t)(arg >> 16));
    spi2_xfer((uint8_t)(arg >> 8));
    spi2_xfer((uint8_t)arg);
    if (cmd == 0) crc = 0x95;                    /* in SPI mode only CMD0 and CMD8 CRCs are checked */
    if (cmd == 8) crc = 0x87;
    spi2_xfer(crc);

    n = 10;                                      /* R1: first byte with bit7 = 0 */
    do { r = spi2_xfer(0xFF); } while ((r & 0x80) && --n);
    return r;
}

/* init the card in SPI mode; returns card type (SD_NONE = no card / no answer) */
static uint8_t sd_init(void) {
    uint8_t i, ocr[4];
    uint32_t t;

    sd_type = SD_NONE;
    spi2_speed(SPI2_BR_SD_INIT);
    T_CS_HIGH();
    SD_CS_HIGH();
    for (i = 0; i < 10; i++) spi2_xfer(0xFF);    /* >= 74 clocks with CS HIGH */

    if (sd_cmd(0, 0) == 0x01) {                  /* CMD0: GO_IDLE_STATE -> enter SPI mode */
        if (sd_cmd(8, 0x1AA) == 0x01) {          /* CMD8: SD v2? 2.7-3.6 V, check pattern 0xAA */
            for (i = 0; i < 4; i++) ocr[i] = spi2_xfer(0xFF);
            if (ocr[2] == 0x01 && ocr[3] == 0xAA) {
                t = ms_ticks;                    /* ACMD41 (HCS = 1) until it answers 0, max 1 s */
                while (sd_cmd(0x80 | 41, 1UL << 30) != 0 && (ms_ticks - t) < 1000U) { }
                if ((ms_ticks - t) < 1000U && sd_cmd(58, 0) == 0) {      /* CMD58: read OCR */
                    for (i = 0; i < 4; i++) ocr[i] = spi2_xfer(0xFF);
                    sd_type = (ocr[0] & 0x40) ? SD_HC : SD_V2;          /* CCS bit */
                }
            }
        } else {                                 /* CMD8 not recognised: SD v1 */
            t = ms_ticks;
            while (sd_cmd(0x80 | 41, 0) != 0 && (ms_ticks - t) < 1000U) { }
            if ((ms_ticks - t) < 1000U) sd_type = SD_V1;
        }
        if (sd_type == SD_V1 || sd_type == SD_V2) {
            if (sd_cmd(16, 512) != 0) sd_type = SD_NONE;   /* CMD16: block length 512 */
        }
    }
    sd_deselect();
    if (sd_type != SD_NONE) spi2_speed(SPI2_BR_SD_FAST);
    return sd_type;
}

/* read one 512-byte block (lba = block number). 1 = ok */
static uint8_t sd_read_once(uint32_t lba, uint8_t *buf) {
    uint32_t t;
    uint16_t i;
    uint8_t tok, ok = 0;
    if (sd_type == SD_NONE) return 0;
    spi2_speed(SPI2_BR_SD_FAST);
    if (sd_type != SD_HC) lba <<= 9;             /* old cards need a byte address */
    if (sd_cmd(17, lba) == 0) {                  /* CMD17: READ_SINGLE_BLOCK */
        t = ms_ticks;
        do { tok = spi2_xfer(0xFF); } while (tok == 0xFF && (ms_ticks - t) < 200U);
        if (tok == 0xFE) {                       /* data start token */
            for (i = 0; i < 512; i++) buf[i] = spi2_xfer(0xFF);
            spi2_xfer(0xFF);                     /* 2 CRC bytes (unused) */
            spi2_xfer(0xFF);
            ok = 1;
        }
    }
    sd_deselect();
    return ok;
}

/* read with retries; re-init the card after a failed try (one glitch must not stop the reader) */
static uint8_t sd_read_block(uint32_t lba, uint8_t *buf) {
    uint8_t n;
    for (n = 0; n < 3; n++) {
        if (sd_type == SD_NONE && sd_init() == SD_NONE) continue;
        if (sd_read_once(lba, buf)) return 1;
        sd_type = SD_NONE;
    }
    return 0;
}

/* write one 512-byte block. 1 = ok */
static uint8_t sd_write_once(uint32_t lba, const uint8_t *buf) {
    uint16_t i;
    uint8_t resp, ok = 0;
    if (sd_type == SD_NONE) return 0;
    spi2_speed(SPI2_BR_SD_FAST);
    if (sd_type != SD_HC) lba <<= 9;
    if (sd_cmd(24, lba) == 0) {                  /* CMD24: WRITE_BLOCK */
        spi2_xfer(0xFF);
        spi2_xfer(0xFE);                         /* data start token */
        for (i = 0; i < 512; i++) spi2_xfer(buf[i]);
        spi2_xfer(0xFF);                         /* dummy CRC */
        spi2_xfer(0xFF);
        resp = spi2_xfer(0xFF);                  /* xxx0 0101 = accepted */
        if ((resp & 0x1F) == 0x05 && sd_wait_ready(500)) ok = 1;   /* wait until the write is done */
    }
    sd_deselect();
    return ok;
}

static uint8_t sd_write_block(uint32_t lba, const uint8_t *buf) {
    uint8_t n;
    for (n = 0; n < 3; n++) {
        if (sd_type == SD_NONE && sd_init() == SD_NONE) continue;
        if (sd_write_once(lba, buf)) return 1;
        sd_type = SD_NONE;
    }
    return 0;
}

static uint16_t tp_read(uint8_t cmd) {               /* command + 2 bytes -> 12-bit result */
    uint16_t v;
    spi2_xfer(cmd);
    v  = (uint16_t)spi2_xfer(0x00) << 8;
    v |= spi2_xfer(0x00);
    return v >> 3;
}

static uint16_t median5(uint16_t *a) {               /* sort 5 values, return the middle one */
    uint8_t i, j;
    uint16_t t;
    for (i = 1; i < 5; i++) {
        t = a[i];
        for (j = i; j > 0 && a[j - 1] > t; j--) a[j] = a[j - 1];
        a[j] = t;
    }
    return a[2];
}

/* read X, Y, Z1 5 times, return medians. Returns 0 if Z1 < 100 (no touch). */
static uint8_t touch_read_raw(uint16_t *x, uint16_t *y, uint16_t *z1) {
    uint16_t xs[5], ys[5], zs[5];
    uint8_t i;
    spi2_speed(SPI2_BR_TOUCH);                       /* slow down if SD ran fast */
    T_CS_LOW();
    for (i = 0; i < 5; i++) {
        xs[i] = tp_read(TP_CMD_X);
        ys[i] = tp_read(TP_CMD_Y);
        zs[i] = tp_read(TP_CMD_Z1);
    }
    T_CS_HIGH();
    *x  = median5(xs);
    *y  = median5(ys);
    *z1 = median5(zs);
    return (*z1 >= TP_Z_MIN);
}

static void touch_init(void) {
    spi2_init();
    T_CS_LOW();
    tp_read(TP_CMD_X);                                /* first command PD = 00 -> PENIRQ enabled */
    T_CS_HIGH();
    AFIO->EXTICR[2] = (AFIO->EXTICR[2] & ~0x0F00U) | 0x0100U;   /* EXTI10 <- PB10 (bits 11:8) */
    EXTI->FTSR |= (1U << 10);
    EXTI->PR    = (1U << 10);
    EXTI->IMR  |= (1U << 10);
    NVIC_EnableIRQ(EXTI15_10_IRQn);
}

static void draw_cross(uint16_t cx, uint16_t cy, uint16_t color) {
    lcd_fill_rect(cx - 10, cy, 21, 1, color);
    lcd_fill_rect(cx, cy - 10, 1, 21, color);
}

/* ------------------------------------------------------------------ settings: last flash page */
#define SETTINGS_ADDR  0x0800FC00UL
#define SETTINGS_MAGIC 0x50414731UL              /* "PAG1" */

typedef struct {
    uint32_t magic;
    int32_t  k[6];          /* calibration: sx = (k0*rx + k1*ry + k2) >> 16, sy = (k3*rx + k4*ry + k5) >> 16 */
    uint32_t bright;        /* brightness level 1..5 (SYS-011) */
    uint32_t check;         /* simple checksum */
} settings_t;

static settings_t cfg;

static uint32_t settings_sum(const settings_t *s) {
    const uint32_t *w = (const uint32_t *)s;
    uint32_t sum = 0x12345678UL, i;
    for (i = 0; i < (sizeof(settings_t) / 4U) - 1U; i++) sum = (sum << 1 | sum >> 31) ^ w[i];
    return sum;
}

static uint8_t settings_load(void) {             /* 1 = valid settings in flash */
    const settings_t *f = (const settings_t *)SETTINGS_ADDR;
    if (f->magic != SETTINGS_MAGIC || f->check != settings_sum(f)) return 0;
    cfg = *f;
    return 1;
}

static void settings_save(void) {
    const uint16_t *h = (const uint16_t *)&cfg;
    volatile uint16_t *dst = (volatile uint16_t *)SETTINGS_ADDR;
    uint32_t i;

    cfg.magic = SETTINGS_MAGIC;
    cfg.check = settings_sum(&cfg);

    __disable_irq();
    FLASH->KEYR = 0x45670123UL;                  /* unlock (two keys in order) */
    FLASH->KEYR = 0xCDEF89ABUL;
    while (FLASH->SR & FLASH_SR_BSY) { }

    FLASH->CR |= FLASH_CR_PER;                   /* page erase */
    FLASH->AR  = SETTINGS_ADDR;
    FLASH->CR |= FLASH_CR_STRT;
    while (FLASH->SR & FLASH_SR_BSY) { }
    FLASH->CR &= ~FLASH_CR_PER;

    FLASH->CR |= FLASH_CR_PG;                    /* program: 16 bits at a time */
    for (i = 0; i < sizeof(settings_t) / 2U; i++) {
        dst[i] = h[i];
        while (FLASH->SR & FLASH_SR_BSY) { }
    }
    FLASH->CR &= ~FLASH_CR_PG;
    FLASH->CR |= FLASH_CR_LOCK;                  /* lock again */
    __enable_irq();
}

/* ------------------------------------------------------------------ touch -> pixel */
static void touch_map(uint16_t rx, uint16_t ry, int16_t *sx, int16_t *sy) {
    int32_t x = (cfg.k[0] * (int32_t)rx + cfg.k[1] * (int32_t)ry + cfg.k[2]) >> 16;
    int32_t y = (cfg.k[3] * (int32_t)rx + cfg.k[4] * (int32_t)ry + cfg.k[5]) >> 16;
    if (x < 0) x = 0;
    if (x > LCD_W - 1) x = LCD_W - 1;
    if (y < 0) y = 0;
    if (y > LCD_H - 1) y = LCD_H - 1;
    *sx = (int16_t)x;
    *sy = (int16_t)y;
}

/* touched: T_IRQ LOW and enough pressure (Z1 >= 100) */
static uint8_t touch_down_raw(uint16_t *rx, uint16_t *ry) {
    uint16_t z;
    if (!T_IRQ_LOW()) return 0;
    return touch_read_raw(rx, ry, &z);
}

static uint8_t  t_is_down = 0;
static uint32_t t_release_ms = 0;
static uint8_t touch_event(int16_t *sx, int16_t *sy) {
    uint16_t rx, ry;
    if (!touch_down_raw(&rx, &ry)) {
        if (t_is_down) { t_is_down = 0; t_release_ms = ms_ticks; }
        touch_flag = 0;                          /* record the interrupt time of the next touch */
        return 0;
    }
    if (t_is_down) return 0;                     /* same touch still going on */
    t_is_down = 1;
    if ((ms_ticks - t_release_ms) < 100U) return 0;   /* ignore a touch if the pen was lifted < 100 ms */
    touch_map(rx, ry, sx, sy);
    return 1;
}

static uint8_t touch_still_down(void) {          /* for long-press checks */
    uint16_t rx, ry;
    return touch_down_raw(&rx, &ry);
}

/* ------------------------------------------------------------------ 3-point calibration (SYS-005) */
static const int16_t cal_px[3] = { 32, 288, 160};    /* three points, not on one line */
static const int16_t cal_py[3] = { 48, 240, 432};

/* wait until the pen is lifted (at least 100 ms) */
static void wait_release(void) {
    uint32_t t = ms_ticks;
    while ((ms_ticks - t) < 100U) {
        if (touch_still_down()) t = ms_ticks;
    }
}

/* wait for a touch on the cross, average 8 readings */
static void cal_get_point(uint16_t *rx, uint16_t *ry) {
    uint32_t sx = 0, sy = 0;
    uint16_t x, y;
    uint8_t n = 0;
    wait_release();
    while (!touch_still_down()) { }
    delay_ms(50);                                /* let the pen settle */
    while (n < 8) {
        if (touch_down_raw(&x, &y)) { sx += x; sy += y; n++; }
        delay_ms(10);
    }
    *rx = (uint16_t)(sx / 8U);
    *ry = (uint16_t)(sy / 8U);
    wait_release();
}

static uint8_t cal_solve(const uint16_t *rx, const uint16_t *ry) {
    int64_t x0 = rx[0], x1 = rx[1], x2 = rx[2];
    int64_t y0 = ry[0], y1 = ry[1], y2 = ry[2];
    int64_t det = (x0 - x2) * (y1 - y2) - (x1 - x2) * (y0 - y2);
    int64_t a, b, d, e;
    if (det > -1000 && det < 1000) return 0;      /* points are almost on one line */

    a = (((int64_t)(cal_px[0] - cal_px[2]) * (y1 - y2) - (int64_t)(cal_px[1] - cal_px[2]) * (y0 - y2)) << 16) / det;
    b = (((x0 - x2) * (cal_px[1] - cal_px[2]) - (x1 - x2) * (cal_px[0] - cal_px[2])) << 16) / det;
    d = (((int64_t)(cal_py[0] - cal_py[2]) * (y1 - y2) - (int64_t)(cal_py[1] - cal_py[2]) * (y0 - y2)) << 16) / det;
    e = (((x0 - x2) * (cal_py[1] - cal_py[2]) - (x1 - x2) * (cal_py[0] - cal_py[2])) << 16) / det;

    cfg.k[0] = (int32_t)a;
    cfg.k[1] = (int32_t)b;
    cfg.k[2] = (int32_t)(((int64_t)cal_px[2] << 16) - a * x2 - b * y2);
    cfg.k[3] = (int32_t)d;
    cfg.k[4] = (int32_t)e;
    cfg.k[5] = (int32_t)(((int64_t)cal_py[2] << 16) - d * x2 - e * y2);
    return 1;
}

static void calibrate(void) {
    uint16_t rx[3], ry[3];
    uint8_t i;
    do {
        for (i = 0; i < 3; i++) {
            lcd_fill(WHITE);
            lcd_text(64, 200, "TOUCH CALIBRATION", BLACK, WHITE);
            lcd_text(48, 224, "Touch the red cross  /3", BLACK, WHITE);
            lcd_char(48 + 21 * FONT_W, 224, (char)('1' + i), BLACK, WHITE);
            draw_cross((uint16_t)cal_px[i], (uint16_t)cal_py[i], RED);
            cal_get_point(&rx[i], &ry[i]);
        }
    } while (!cal_solve(rx, ry));                /* bad reading: start again */
    settings_save();
}

#define DONE_X 100
#define DONE_Y 320
#define DONE_W 120
#define DONE_H 44
static void calibration_check(void) {
    static const int16_t vx[5] = {20, 299, 20, 299, 160};
    static const int16_t vy[5] = {40, 40, 435, 435, 240};
    int16_t sx, sy;
    int32_t best, d, dx, dy;
    uint16_t x;
    uint8_t i;

    lcd_fill(WHITE);
    lcd_fill_rect(0, 0, LCD_W, BAR_H, DGRAY);
    lcd_text(8, 4, "CAL CHECK: touch crosses, then DONE", WHITE, DGRAY);
    for (i = 0; i < 5; i++) draw_cross((uint16_t)vx[i], (uint16_t)vy[i], RED);
    lcd_fill_rect(DONE_X, DONE_Y, DONE_W, DONE_H, DGRAY);                 /* DONE button (NEXT works too) */
    lcd_text(DONE_X + (DONE_W - 4 * FONT_W) / 2, DONE_Y + (DONE_H - 16) / 2, "DONE", WHITE, DGRAY);
    lcd_fill_rect(0, FOOT_Y, LCD_W, LCD_H - FOOT_Y, LGRAY);
    btn_flag[0] = 0;

    while (1) {
        if (touch_event(&sx, &sy)) {
            if (sx >= DONE_X && sx < DONE_X + DONE_W && sy >= DONE_Y && sy < DONE_Y + DONE_H) break;
            best = 1000000;
            for (i = 0; i < 5; i++) {            /* nearest cross (distance^2) */
                dx = sx - vx[i]; dy = sy - vy[i];
                d = dx * dx + dy * dy;
                if (d < best) best = d;
            }
            d = 0;
            while ((d + 1) * (d + 1) <= best) d++;      /* integer square root */
            lcd_fill_rect((uint16_t)(sx > 1 ? sx - 1 : 0), (uint16_t)(sy > 1 ? sy - 1 : 0), 3, 3, BLUE);
            lcd_fill_rect(0, FOOT_Y, LCD_W, LCD_H - FOOT_Y, LGRAY);
            x = lcd_text(8, FOOT_Y + 4, "x=", BLACK, LGRAY);
            lcd_num(x, FOOT_Y + 4, (uint32_t)sx, 3, BLACK, LGRAY);
            x = lcd_text(x + 24, FOOT_Y + 4, " y=", BLACK, LGRAY);
            lcd_num(x, FOOT_Y + 4, (uint32_t)sy, 3, BLACK, LGRAY);
            x = lcd_text(x + 24, FOOT_Y + 4, "  err=", BLACK, LGRAY);
            lcd_num(x, FOOT_Y + 4, (uint32_t)d, 3, BLACK, LGRAY);
            lcd_text(x + 24, FOOT_Y + 4, (d <= 10) ? " px OK  " : " px FAIL", BLACK, LGRAY);
        }
        if (btn_flag[0]) {
            delay_ms(30);
            btn_flag[0] = 0;
            TEST_LOW();
            if (!(GPIOB->IDR & (1U << 0))) break;
        }
    }
    while (!(GPIOB->IDR & (1U << 0))) { }        /* wait for NEXT release */
    delay_ms(50);
    btn_flag[0] = btn_flag[1] = 0;
    TEST_LOW();
}

/* ------------------------------------------------------------------ reading screen */
static void draw_page_ul(uint16_t n);            /* defined below */
#define ZONE_LEFT   (LCD_W / 3)                  /* x < 106: previous page */
#define ZONE_RIGHT  (LCD_W * 2 / 3)              /* x >= 213: next page */

static void turn_page(int8_t dir, uint32_t t_input) {     /* dir: +1 NEXT, -1 PREV */
    uint16_t old = cur_page;
    if (dir > 0 && cur_page + 1U < total_pages) cur_page++;
    if (dir < 0 && cur_page > 0U)               cur_page--;
    if (cur_page != old) {                       /* SYS-009: ignore at the ends */
        TEST_HIGH();
        draw_page_ul(cur_page);
        TEST_LOW();
        draw_footer(ms_ticks - t_input);         /* input -> page fully drawn */
    }
}

/* brightness box: tap a square = level, tap outside = close and save */
static void brightness_menu(void) {
    int16_t sx, sy;
    uint8_t i, old_level = bl_level, old_night = night;
    uint32_t t = ms_ticks;
    draw_brightness_bar();
    wait_release();
    t_is_down = 0;
    while ((ms_ticks - t) < 8000U) {             /* close after 8 s without input */
        if (!touch_event(&sx, &sy)) continue;
        t = ms_ticks;
        if (sy < BAR_BOX_Y || sy >= BAR_BOX_Y + BAR_BOX_H || sx < BAR_BOX_X || sx >= BAR_BOX_X + BAR_BOX_W)
            break;                               /* outside the box -> close */
        for (i = 0; i < 5; i++) {
            if (sx >= SEG_X0 + i * SEG_STEP - 5 && sx < SEG_X0 + i * SEG_STEP + SEG_W + 5 &&
                sy >= SEG_Y - 10 && sy < SEG_Y + SEG_H + 10) {
                set_brightness(i + 1U);
                draw_brightness_bar();
            }
        }
        if (sx >= NB_X && sx < NB_X + NB_W && sy >= NB_Y && sy < NB_Y + NB_H) {
            apply_night(!night);                 /* night mode on / off */
            draw_brightness_bar();
        }
    }
    if (bl_level != old_level || night != old_night) {   /* SYS-011: keep after power off */
        cfg.bright = (uint32_t)bl_level | ((uint32_t)night << 8);
        settings_save();
    }
    if (night != old_night) lcd_fill(txt_bg);    /* margins get the new background too */
    draw_page_ul(cur_page);
    draw_footer(0);
}

/* ------------------------------------------------------------------ home screen + settings */
/* big text: each font pixel is a scale x scale square, one window per char */
static void lcd_text_big(uint16_t x, uint16_t y, const char *s, uint8_t scale, uint16_t fg, uint16_t bg) {
    uint8_t r, rr, col, k, c, bits;
    while (*s) {
        c = (uint8_t)*s++;
        if (c < FONT_FIRST || c > FONT_LAST) c = '?';
        lcd_window(x, y, x + FONT_W * scale - 1, y + FONT_H * scale - 1);
        spi1_16bit(1);
        for (r = 0; r < FONT_H; r++) {
            for (rr = 0; rr < scale; rr++) {
                bits = font8x16[c - FONT_FIRST][r];
                for (col = 0; col < FONT_W; col++) {
                    for (k = 0; k < scale; k++) spi1_write16((bits & 0x80) ? fg : bg);
                    bits <<= 1;
                }
            }
        }
        spi1_16bit(0);
        lcd_end();
        x += FONT_W * scale;
    }
}

static void draw_home_icon(uint16_t x0, uint16_t y0, uint16_t fg, uint16_t bg) {   /* 24 x 22 house */
    uint8_t k;
    for (k = 0; k < 9; k++) lcd_fill_rect(x0 + 12 - k, y0 + 2 + k, 2 * k + 1, 1, fg);  /* roof */
    lcd_fill_rect(x0 + 5, y0 + 11, 15, 10, fg);                                      /* body */
    lcd_fill_rect(x0 + 10, y0 + 14, 5, 7, bg);                                       /* door */
}

#define ICON_HIT(x, y)  ((y) < 40 && (x) < 64)
#define LIB_TOP  40                              /* library rows start below the icon area */

/* home screen buttons */
#define HB_X    50
#define HB_W    220
#define HB_H    70
#define LIB_Y   210
#define SET_Y   310

static void draw_home(void) {
    lcd_fill(UI_BG);
    lcd_text_big(LCD_W / 2 - 7 * 12, 90, "PagePal", 3, UI_FG, UI_BG);   /* 7 letters x 24 px */

    lcd_fill_rect(HB_X, LIB_Y, HB_W, HB_H, DGRAY);
    draw_books_icon(HB_X + 24, LIB_Y + 23, WHITE);
    lcd_text_big(HB_X + 70, LIB_Y + 19, "LIBRARY", 2, WHITE, DGRAY);   /* 16 x 32 letters */

    lcd_fill_rect(HB_X, SET_Y, HB_W, HB_H, LGRAY);
    lcd_fill_rect(HB_X + 24, SET_Y + 24, 24, 3, BLACK);                 /* settings icon: 3 sliders */
    lcd_fill_rect(HB_X + 24, SET_Y + 33, 24, 3, BLACK);
    lcd_fill_rect(HB_X + 24, SET_Y + 42, 24, 3, BLACK);
    lcd_fill_rect(HB_X + 30, SET_Y + 21, 5, 9, BLACK);
    lcd_fill_rect(HB_X + 39, SET_Y + 30, 5, 9, BLACK);
    lcd_fill_rect(HB_X + 28, SET_Y + 39, 5, 9, BLACK);
    lcd_text_big(HB_X + 62, SET_Y + 19, "SETTINGS", 2, BLACK, LGRAY);
}

/* home screen: 1 = library, 2 = settings */
static uint8_t home_screen(void) {
    int16_t sx, sy;
    draw_home();
    wait_release();
    while (1) {
        if (!touch_event(&sx, &sy)) continue;
        if (sx < HB_X || sx >= HB_X + HB_W) continue;
        if (sy >= LIB_Y && sy < LIB_Y + HB_H) return 1;
        if (sy >= SET_Y && sy < SET_Y + HB_H) return 2;
    }
}

/* settings: brightness (5 levels), night mode, touch calibration */
#define ST_SEG_Y  110
#define ST_SEG_H  40
#define NM_Y      200
#define CAL_Y     270
#define ST_BX     40
#define ST_BW     240
#define ST_BH     50
#define PREV_Y    360

static void draw_settings(void) {
    uint8_t i;
    uint16_t x;
    lcd_fill(UI_BG);
    lcd_fill_rect(0, 0, LCD_W, BAR_H, DGRAY);
    draw_home_icon(8, 1, WHITE, DGRAY);
    lcd_fill_rect(40, 0, 1, BAR_H, LGRAY);
    lcd_text(48, 4, "SETTINGS", WHITE, DGRAY);

    x = lcd_text(SEG_X0, 82, "Brightness  ", UI_FG, UI_BG);
    x = lcd_num(x, 82, (uint32_t)bl_level * 20U, 3, UI_FG, UI_BG);
    lcd_text(x, 82, "%", UI_FG, UI_BG);
    for (i = 0; i < 5; i++)
        lcd_fill_rect(SEG_X0 + i * SEG_STEP, ST_SEG_Y, SEG_W, ST_SEG_H, (i < bl_level) ? YELLOW : LGRAY);

    lcd_fill_rect(ST_BX, NM_Y, ST_BW, ST_BH, night ? YELLOW : LGRAY);
    lcd_text(ST_BX + 48, NM_Y + 17, night ? "Night mode: ON " : "Night mode: OFF", BLACK, night ? YELLOW : LGRAY);

    lcd_fill_rect(ST_BX, CAL_Y, ST_BW, ST_BH, LGRAY);
    lcd_text(ST_BX + 60, CAL_Y + 17, "Calibrate touch", BLACK, LGRAY);

    lcd_text(ST_BX, PREV_Y - 22, "Page preview:", UI_FG, UI_BG);        /* book page in these colours */
    lcd_fill_rect(ST_BX, PREV_Y, ST_BW, 50, txt_bg);                     /* text preview */
    lcd_text(ST_BX + 16, PREV_Y + 17, "Alice was beginning to", txt_fg, txt_bg);
}

static void settings_screen(void) {
    int16_t sx, sy;
    uint8_t i, old_level = bl_level, old_night = night;
    draw_settings();
    wait_release();
    while (1) {
        if (!touch_event(&sx, &sy)) continue;
        if (ICON_HIT(sx, sy)) break;                                       /* home icon -> home screen */
        for (i = 0; i < 5; i++) {
            if (sx >= SEG_X0 + i * SEG_STEP - 5 && sx < SEG_X0 + i * SEG_STEP + SEG_W + 5 &&
                sy >= ST_SEG_Y - 10 && sy < ST_SEG_Y + ST_SEG_H + 10) {
                set_brightness(i + 1U);
                draw_settings();
            }
        }
        if (sx >= ST_BX && sx < ST_BX + ST_BW) {
            if (sy >= NM_Y && sy < NM_Y + ST_BH) {
                apply_night(!night);
                draw_settings();
            } else if (sy >= CAL_Y && sy < CAL_Y + ST_BH) {
                calibrate();                                               /* new coefficients to flash */
                calibration_check();
                draw_settings();
            }
        }
    }
    if (bl_level != old_level || night != old_night) {                     /* SYS-011: save to flash */
        cfg.bright = (uint32_t)bl_level | ((uint32_t)night << 8);
        settings_save();
    }
}

/* ------------------------------------------------------------------ FatFs disk interface (diskio.h) */
/* FatFs needs these 5 functions to reach the card */
DSTATUS disk_status(BYTE pdrv) {
    return (pdrv == 0 && sd_type != SD_NONE) ? 0 : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv) {
    if (pdrv != 0) return STA_NOINIT;
    return (sd_init() != SD_NONE) ? 0 : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv != 0) return RES_NOTRDY;
    while (count--) {
        if (!sd_read_block(sector++, buff)) return RES_ERROR;
        buff += 512;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv != 0) return RES_NOTRDY;
    while (count--) {
        if (!sd_write_block(sector++, buff)) return RES_ERROR;
        buff += 512;
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    (void)buff;
    if (pdrv != 0 || (sd_type == SD_NONE && sd_init() == SD_NONE)) return RES_NOTRDY;
    if (cmd == CTRL_SYNC) {                      /* pending write finished? */
        spi2_speed(SPI2_BR_SD_FAST);
        if (sd_select()) { sd_deselect(); return RES_OK; }
        return RES_ERROR;
    }
    return RES_PARERR;
}

/* ------------------------------------------------------------------ mount card (SYS-001) */
static void no_card_screen(void) {
    lcd_fill(UI_BG);
    lcd_text(120, 200, "NO SD CARD", UI_FG, UI_BG);
    lcd_text(84, 232, "Insert a FAT32 card", UI_FG, UI_BG);
    lcd_text(100, 250, "with .txt books", UI_FG, UI_BG);
}

static void mount_card(void) {
    uint8_t shown = 0;
    FRESULT r;
    while ((r = f_mount(&fs, "", 1)) != FR_OK) { /* 1 = mount now: checks card + FAT32 */
        if (!shown) { no_card_screen(); shown = 1; }
        /* debug line: why it failed */
        lcd_text(60, 300, (sd_type == SD_NONE) ? "card: no answer   " : "card ok, no FAT32 ", UI_SUB, UI_BG);
        (void)lcd_num(60 + 18 * FONT_W, 300, (uint32_t)r, 2, UI_SUB, UI_BG);
        delay_ms(2000);                          /* retry every 2 s */
    }
}

/* ------------------------------------------------------------------ bookmarks: BOOKMARK.DAT */
/* record: 12-byte file name + 4-byte page. Max 32 books = 512 bytes. */
#define BM_FILE  "BOOKMARK.DAT"
#define BM_MAX   32

typedef struct {
    char     name[12];
    uint32_t page;
} bookmark_t;

static bookmark_t bm[BM_MAX];
static uint8_t    n_bm = 0;

static uint8_t name_eq(const char *a, const char *b) {     /* compare at most 12 characters */
    uint8_t i;
    for (i = 0; i < 12; i++) {
        if (a[i] != b[i]) return 0;
        if (a[i] == 0) return 1;
    }
    return 1;
}

static void bm_load(void) {
    FIL f;
    UINT br = 0;
    n_bm = 0;
    if (f_open(&f, BM_FILE, FA_READ) != FR_OK) return;     /* no file -> no bookmarks */
    if (f_read(&f, bm, sizeof(bm), &br) == FR_OK) n_bm = (uint8_t)(br / sizeof(bookmark_t));
    f_close(&f);
}

static uint32_t bm_get(const char *name) {
    uint8_t i;
    for (i = 0; i < n_bm; i++) if (name_eq(bm[i].name, name)) return bm[i].page;
    return 0;                                    /* never opened -> page 1 */
}
#define BM_PAGE(v)   ((v) & 0xFFFFU)             /* saved page (from 0) */
#define BM_TOTAL(v)  ((v) >> 16)                 /* total pages of the book */

static void bm_save(const char *name, uint32_t page) {
    FIL f;
    UINT bw;
    uint8_t i, k;
    for (i = 0; i < n_bm; i++) if (name_eq(bm[i].name, name)) break;
    if (i == n_bm) {                             /* new book: append to the table */
        if (n_bm >= BM_MAX) i = BM_MAX - 1U;     /* table full: overwrite the last record */
        else n_bm++;
        for (k = 0; k < 12; k++) bm[i].name[k] = 0;
        for (k = 0; k < 12 && name[k]; k++) bm[i].name[k] = name[k];
    }
    bm[i].page = (page & 0xFFFFU) | ((uint32_t)total_pages << 16);
    if (f_open(&f, BM_FILE, FA_OPEN_ALWAYS | FA_WRITE) != FR_OK) return;
    f_write(&f, bm, (UINT)n_bm * sizeof(bookmark_t), &bw);  /* write the whole table from the start */
    f_close(&f);                                 /* closing writes FAT and directory to the card */
}

/* ------------------------------------------------------------------ library screen (SYS-002/003) */
#define MAX_BOOKS 10
#define ROW_H     40

typedef struct {
    char     name[13];
    uint32_t size;
} book_t;

static book_t  books[MAX_BOOKS];
static uint8_t n_books = 0;

static uint8_t is_txt(const char *n) {           /* ends with ".TXT" (8.3 names are upper case) */
    while (*n && *n != '.') n++;
    return (n[0] == '.' && n[1] == 'T' && n[2] == 'X' && n[3] == 'T' && n[4] == 0);
}

static uint8_t scan_books(void) {                /* 1 = directory read ok */
    DIR dir;
    FILINFO fno;
    uint8_t k;
    n_books = 0;
    if (f_opendir(&dir, "/") != FR_OK) return 0;
    while (n_books < MAX_BOOKS && f_readdir(&dir, &fno) == FR_OK && fno.fname[0]) {
        if (fno.fattrib & (AM_DIR | AM_HID | AM_SYS)) continue;
        if (!is_txt(fno.fname)) continue;
        for (k = 0; k < 13; k++) books[n_books].name[k] = fno.fname[k];
        books[n_books].size = fno.fsize;
        n_books++;
    }
    f_closedir(&dir);
    return 1;
}

static void draw_library(void) {
    uint8_t i;
    uint16_t y, x;
    uint32_t v;
    lcd_fill(UI_BG);
    lcd_fill_rect(0, 0, LCD_W, BAR_H, DGRAY);
    draw_home_icon(8, 1, WHITE, DGRAY);                  /* home icon -> home screen */
    lcd_fill_rect(40, 0, 1, BAR_H, LGRAY);
    lcd_text(48, 4, "LIBRARY", WHITE, DGRAY);
    x = lcd_num(LCD_W - 8 - 8 * FONT_W, 4, n_books, 2, WHITE, DGRAY);
    lcd_text(x, 4, " books", WHITE, DGRAY);
    if (n_books == 0) {
        lcd_text(56, 220, "No .txt books on card", UI_FG, UI_BG);
        return;
    }
    for (i = 0; i < n_books; i++) {
        y = LIB_TOP + i * ROW_H;
        lcd_text(12, y + 4, books[i].name, UI_FG, UI_BG);
        x = lcd_num(12, y + 21, (books[i].size + 1023U) / 1024U, 1, UI_SUB, UI_BG);
        lcd_text(x, y + 21, " KB", UI_SUB, UI_BG);
        v = bm_get(books[i].name);
        x = lcd_text(LCD_W - 12 - 9 * FONT_W, y + 4, "p. ", UI_FG, UI_BG);
        lcd_num(x, y + 4, BM_PAGE(v) + 1U, 6, UI_FG, UI_BG);
        if (BM_TOTAL(v) != 0U) {                 /* read percentage */
            x = lcd_num(LCD_W - 12 - 4 * FONT_W, y + 21, ((BM_PAGE(v) + 1U) * 100U) / BM_TOTAL(v), 3, UI_SUB, UI_BG);
            lcd_text(x, y + 21, "%", UI_SUB, UI_BG);
        }
        lcd_fill_rect(0, y + ROW_H - 1, LCD_W, 1, UI_SUB);     /* row separator */
    }
}

/* show the library, return the touched book index. 0xFF on card problem. */
static uint8_t library_screen(void) {
    int16_t sx, sy;
    uint32_t t;
    bm_load();
    if (!scan_books()) return 0xFF;
    draw_library();
    wait_release();
    t = ms_ticks;
    while (1) {
        if (touch_event(&sx, &sy)) {
            if (ICON_HIT(sx, sy)) return 0xFE;                               /* home icon -> home screen */
            if (sy >= LIB_TOP) {
                uint8_t row = (uint8_t)((sy - LIB_TOP) / ROW_H);
                if (row < n_books) {
                    lcd_fill_rect(0, LIB_TOP + row * ROW_H, 6, ROW_H - 1, BLUE);   /* selected mark */
                    return row;
                }
            }
        }
        if (n_books == 0 && (ms_ticks - t) >= 2000U) return 0xFF;    /* no books: check again every 2 s */
    }
}

/* ------------------------------------------------------------------ reading a book */

/* ------------------------------------------------------------------ underlines */
#define UL_MAX 100

static uint32_t ul[UL_MAX];                      /* (page << 8) | row */
static uint8_t  n_ul = 0;
static char     ul_file[13];                     /* e.g. PRIDE.UND */

static void ul_set_file(const char *book) {      /* book name with .UND extension */
    uint8_t i = 0;
    while (book[i] && book[i] != '.' && i < 8) { ul_file[i] = book[i]; i++; }
    ul_file[i++] = '.'; ul_file[i++] = 'U'; ul_file[i++] = 'N'; ul_file[i++] = 'D';
    ul_file[i] = 0;
}

static void ul_load(void) {
    FIL f;
    UINT br = 0;
    n_ul = 0;
    if (f_open(&f, ul_file, FA_READ) != FR_OK) return;       /* no file -> no underlines */
    if (f_read(&f, ul, sizeof(ul), &br) == FR_OK) n_ul = (uint8_t)(br / 4U);
    f_close(&f);
}

static void ul_save(void) {
    FIL f;
    UINT bw;
    if (f_open(&f, ul_file, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return;
    f_write(&f, ul, (UINT)n_ul * 4U, &bw);
    f_close(&f);
}

static int16_t ul_find(uint16_t page, uint8_t row) {
    uint32_t key = ((uint32_t)page << 8) | row;
    uint8_t i;
    for (i = 0; i < n_ul; i++) if (ul[i] == key) return i;
    return -1;
}

static void ul_toggle(uint16_t page, uint8_t row) {
    int16_t k = ul_find(page, row);
    if (k >= 0) ul[k] = ul[--n_ul];              /* delete: move the last record into the gap */
    else if (n_ul < UL_MAX) ul[n_ul++] = ((uint32_t)page << 8) | row;
    else return;                                 /* list full */
    ul_save();
}

/* line under the written part, on the bottom pixel row */
static void draw_underline(uint8_t row) {
    uint8_t len = 0;
    while (len < COLS && lines[row][len]) len++;
    while (len > 0 && lines[row][len - 1] == ' ') len--;
    if (len == 0) return;
    lcd_fill_rect(TEXT_X, TEXT_Y + row * FONT_H + FONT_H - 1, len * FONT_W, 1, night ? YELLOW : BLUE);
}

static void draw_page_ul(uint16_t n) {           /* page + its underlines */
    uint8_t r;
    draw_page(n);
    for (r = 0; r < ROWS; r++) if (ul_find(n, r) >= 0) draw_underline(r);
}

#define DIM_AFTER_MS  60000U                     /* 60 s */
#define DIM_DUTY      5U                         /* 5 % duty */

static void read_book(uint8_t sel) {
    static const uint8_t btn_pin[2] = {0, 5};   /* NEXT = PB0, PREV = PB5 */
    uint8_t  ready[2] = {0, 0};
    uint32_t last_low[2] = {0, 0};
    uint8_t  i, k, low, other_low;
    uint8_t  bm_dirty = 0;
    uint8_t  dimmed = 0;                         /* auto-dim active */
    uint32_t last_input = 0;                     /* time of the last touch / button */
    uint32_t last_turn = 0, t_down, t_index;
    uint16_t shown_page, x;
    int16_t  sx, sy;

    for (k = 0; k < 13; k++) cur_name[k] = books[sel].name[k];
    if (f_open(&bf, cur_name, FA_READ) != FR_OK) return;
    bk_size  = f_size(&bf);
    bk_valid = 0;

    /* screen 4: indexing */
    lcd_fill(UI_BG);
    lcd_text(128, 200, "INDEXING", UI_FG, UI_BG);
    lcd_text((uint16_t)(LCD_W / 2 - 4 * 13), 222, "             ", UI_FG, UI_BG);
    k = 0; while (cur_name[k]) k++;
    lcd_text((uint16_t)(LCD_W / 2 - k * 4), 222, cur_name, UI_FG, UI_BG);
    lcd_fill_rect(PB_X, PB_Y, PB_W, PB_H, DGRAY);
    lcd_fill_rect(PB_X + 2, PB_Y + 2, PB_W - 4, PB_H - 4, UI_BG);
    t_index = ms_ticks;
    build_page_index();
    t_index = ms_ticks - t_index;
    x = lcd_text(LCD_W / 2 - 9 * 8, PB_Y + 60, "Done in ", UI_FG, UI_BG);   /* SYS-010: <= 10 s */
    x = lcd_num(x, PB_Y + 60, t_index, 1, UI_FG, UI_BG);
    lcd_text(x, PB_Y + 60, " ms", UI_FG, UI_BG);
    delay_ms(1000);

    ul_set_file(cur_name);                       /* underlines of this book */
    ul_load();

    cur_page = (uint16_t)BM_PAGE(bm_get(cur_name));   /* SYS-003: saved page or 1 */
    if (cur_page >= total_pages) cur_page = (uint16_t)(total_pages - 1U);
    shown_page = cur_page;

    lcd_fill(txt_bg);
    draw_page_ul(cur_page);
    draw_footer(0);
    last_input = ms_ticks;
    wait_release();
    btn_flag[0] = btn_flag[1] = 0;

    while (1) {
        /* ---- bookmark: save 1 s after the last page turn (SYS-010: within 2 s) ---- */
        if (bm_dirty && (ms_ticks - last_turn) >= 1000U) {
            bm_save(cur_name, cur_page);
            bm_dirty = 0;
        }

        /* ---- auto-dim: backlight 5 % after 60 s without input ---- */
        if (!dimmed && (ms_ticks - last_input) >= DIM_AFTER_MS) {
            TIM2->CCR2 = DIM_DUTY;               /* bl_level unchanged, restored to the same level */
            dimmed = 1;
        }

        /* ---- touch ---- */
        if (touch_event(&sx, &sy)) {
            last_input = ms_ticks;
            if (dimmed) {                        /* first touch only wakes the screen */
                dimmed = 0;
                set_brightness(bl_level);
                continue;
            }
            t_down = touch_flag ? touch_time : ms_ticks;
            if ((ms_ticks - t_down) > 1000U) t_down = ms_ticks;
            if (ICON_HIT(sx, sy)) {              /* library icon -> library (SYS-008) */
                lcd_fill_rect(0, 0, 40, BAR_H, YELLOW);
                break;
            } else if (sy >= FOOT_Y) {           /* progress bar: jump to that percentage */
                int32_t tp = ((int32_t)(sx - PBAR_X) * total_pages) / PBAR_W;
                if (tp < 0) tp = 0;
                if (tp >= (int32_t)total_pages) tp = total_pages - 1;
                if ((uint16_t)tp != cur_page) {
                    cur_page = (uint16_t)tp;
                    TEST_HIGH();
                    draw_page_ul(cur_page);
                    TEST_LOW();
                    draw_footer(0);
                }
            } else if (sy >= TEXT_Y) {
                if (sx < ZONE_LEFT)        turn_page(-1, t_down);
                else if (sx >= ZONE_RIGHT) turn_page(+1, t_down);
                else {                           /* middle: 1 s hold = brightness, short tap = underline */
                    while (touch_still_down() && (ms_ticks - t_down) < 1000U) { }
                    if ((ms_ticks - t_down) >= 1000U && touch_still_down()) {
                        brightness_menu();
                    } else if (sy < FOOT_Y) {
                        uint8_t row = (uint8_t)((sy - TEXT_Y) / FONT_H);
                        if (lines[row][0]) {
                            ul_toggle(cur_page, row);
                            draw_text_line(row, lines[row]);         /* redraw the line */
                            if (ul_find(cur_page, row) >= 0) draw_underline(row);
                        }
                    }
                }
            }
        }

        /* ---- buttons ---- */
        for (i = 0; i < 2; i++) {
            low = !(GPIOB->IDR & (1U << btn_pin[i]));
            if (low) last_low[i] = ms_ticks;
            else if ((ms_ticks - last_low[i]) >= 50U) ready[i] = 1;

            if (btn_flag[i] && (ms_ticks - btn_time[i]) >= 30U) {
                other_low = !(GPIOB->IDR & (1U << btn_pin[1U - i]));
                if (low && ready[i] && !other_low) {
                    ready[i] = 0;
                    last_input = ms_ticks;
                    if (dimmed) {                /* if dimmed, only wake up */
                        dimmed = 0;
                        set_brightness(bl_level);
                    } else {
                        turn_page((i == 0) ? +1 : -1, btn_time[i]);
                    }
                }
                TEST_LOW();
                btn_flag[i] = 0;
            }
        }

        if (cur_page != shown_page) {            /* page changed -> bookmark will be saved */
            shown_page = cur_page;
            bm_dirty = 1;
            last_turn = ms_ticks;
        }
    }

    if (bm_dirty) bm_save(cur_name, cur_page);   /* always save before leaving */
    f_close(&bf);
}

/* ------------------------------------------------------------------ main */
int main(void) {
    uint8_t need_cal, sel;

    systick_init(clock_init());
    gpio_init();
    pwm_init();
    spi1_init();
    lcd_init();
    buttons_init();
    spi2_init();
    (void)sd_init();                             /* put the card in SPI mode before any touch traffic */
    touch_init();

    /* settings (calibration + brightness) from flash; calibrate if none or PREV is held */
    need_cal = !settings_load();
    if (need_cal) cfg.bright = 5;
    set_brightness((uint8_t)(cfg.bright & 0xFFU));      /* bits 0..7: brightness level */
    apply_night((uint8_t)((cfg.bright >> 8) & 1U));     /* bit 8: night mode */
    if (!(GPIOB->IDR & (1U << 5))) need_cal = 1;
    if (need_cal) {
        while (!(GPIOB->IDR & (1U << 5))) { }    /* wait for PREV release */
        calibrate();
        calibration_check();
    }

    while (1) {
        if (home_screen() == 2) {                /* home screen: 1 = library, 2 = settings */
            settings_screen();
            continue;
        }
        while (1) {
            mount_card();                        /* SYS-001 */
            sel = library_screen();              /* SYS-002 */
            if (sel == 0xFE) break;              /* home icon -> home screen */
            if (sel == 0xFF) { f_mount(0, "", 0); continue; }   /* card problem / no books: retry */
            read_book(sel);                      /* SYS-003 ... SYS-011, back via the library icon */
            if (sd_type == SD_NONE) f_mount(0, "", 0);
        }
    }
}
