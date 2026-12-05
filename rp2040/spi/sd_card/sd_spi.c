#include "rp2040.h"
#include <stdint.h>

void PUT32(uint32_t, uint32_t);
uint32_t GET32(uint32_t);

// --- SPI CSピン定義 ---
#define BIT_CS  (1u << 13)

static int sdhc;   // 1: SDHC/SDXC(ブロックアドレス), 0: バイトアドレス

#define TEST_LBA      10000u     /* テスト領域の先頭(ファイルシステムが使っていない場所を選ぶ) */
#define TEST_BLOCKS   4u          /* テストするブロック数 */
#define TEST_BYTES    (512u * TEST_BLOCKS)

static uint8_t orig[TEST_BYTES];  /* 元の内容のバックアップ */
static uint8_t wbuf[TEST_BYTES];  /* 書き込みデータ */
static uint8_t rbuf[TEST_BYTES];  /* 読み戻しデータ */

int test_rc;                      /* 失敗した SD 関数の戻り値(デバッガで確認用) */


static void reset_subsys(void)
{
    // リセットビット設定
    unsigned int rb;
    // IO_BANK0:5, PADS_BANK0:8, PLL_SYS:12, SPI1:17, TIMER:21
    rb = (1u << 5) | (1u << 8) | (1u << 12) | (1u << 17) | (1u << 21);
    // リセット状態を解除する（=使える状態にする）
    PUT32(RESETS_RESET_CLR, rb);
    // リセットが完了していればループを抜ける
    while (!(GET32(RESETS_RESET_DONE_RW) & rb));
}

// クロック初期化
static void clock_init(void)
{
    // システムクロックを100MHzに設定
    PUT32(CLK_SYS_RESUS_CTRL_RW, 0x00u);                 // RESUS無効化、time out を0サイクルに設定
    PUT32(XOSC_STARTUP_RW, 0xC4u);                       // 256 * 196 = 50176 cycles に設定
    PUT32(XOSC_CTRL_RW, 0xAA0u | (0xFABu << 12));        // 水晶発振器を1-15MHzレンジに設定、水晶発振器enable
    while (!(GET32(XOSC_STATUS_RW) & 0x80000000u));      // 発振器の動作確認

    PUT32(CLK_REF_CTRL_RW, 0x2u);                       // SRC -> XOSC_CLKSRC
    while((GET32(CLK_REF_SELECTED_RW) != (1u << 2)));   // 切り替え完了待ち

    // PLL_SYSを100MHzに設定する
    // 12MHz / 1 * 100 = 1200MHz (VCO), /6 /2 = 100MHz
    PUT32(PLL_SYS_PWR_RW, (1u << 5) | (1u << 3) | (1u << 2) | (1u << 0));  // PWR 電源off
    PUT32(PLL_SYS_CS_RW, 1u);                           // REFDIV=1
    PUT32(PLL_SYS_FBDIV_INT_RW, 100u);
    PUT32(PLL_SYS_PWR_RW, (1u << 3) | (1u << 2));       // POSTDIVPD=1で保持
    while (!(GET32(PLL_SYS_CS_RW) & (1u << 31)));       // PLLのロック状況を確認
    PUT32(PLL_SYS_PRIM_RW, (6u << 16) | (2u << 12));    // PD1->6, PD2->2
    PUT32(PLL_SYS_PWR_RW, (1u << 2));                   // VCOPD=0, POSTDIVPD=0, DSMPD=1(維持), PD=0

    // clk_sys -> PLL_SYS
    PUT32(CLK_SYS_CTRL_CLR, (1u << 0));                  // SRCを一旦CLK_REF(=XOSC)に退避する
    while (!(GET32(CLK_SYS_SELECTED_RW) & (1u << 0)));   // 切り替え完了待ち
    PUT32(CLK_SYS_CTRL_CLR, 0x7u << 5);                  // AUXSRC 7:5bits クリア -> PLL_SYS
    PUT32(CLK_SYS_CTRL_RW, 0x1u << 0);                   // SRC -> CLKSRC_CLK_SYS_AUX
    while (!(GET32(CLK_SYS_SELECTED_RW) & (1u << 1)));   // 切り替え完了待ち(bit1を確認すること)

    PUT32(CLK_PERI_CTRL_CLR, (1u << 11));                // 一旦Disable
    PUT32(CLK_PERI_CTRL_RW, (1u << 11) | (0x1u << 5));   // enable, CLKSRC_PLL_SYS

    // ウォッチドッグの設定(1MHz(=1μs)に設定)
    PUT32(WATCHDOG_TICK_RW, ((1u << 9) | 12u)); // clk_tickはclk_refベースのため、XOSCの12(MHz)を設定
}

// static void delay_us(uint32_t microsec)
// {
//     uint32_t start = GET32(TIMER_TIMERAWL_RW);
//     while ((GET32(TIMER_TIMERAWL_RW) - start) < microsec);
// }

static void delay_ms(uint32_t millisec)
{
    uint32_t start = GET32(TIMER_TIMERAWL_RW);
    while ((GET32(TIMER_TIMERAWL_RW) - start) < (millisec * 1000u));
}

static void led_init(void)
{
    uint32_t ra;
    PUT32(SIO_GPIO_OE_CLR, 1u << 25);  // GPIO25出力を無効化（初期化のための安全動作）
    PUT32(SIO_GPIO_OUT_CLR, 1u << 25); // GPIO25の値をクリア
    ra = GET32(PADS_BANK0_GPIO25_RW);
    ra ^= 0x40; // if input disabled then enable
    ra &= 0xC0; // if output disabled then enable
    PUT32(PADS_BANK0_GPIO25_XOR, ra);
    PUT32(IO_BANK0_GPIO25_CTRL_RW, 5u); // SIO
    PUT32(SIO_GPIO_OE_SET, 1u << 25);   // GPIO25出力を有効化
}

static void led_on(void)
{
    PUT32(SIO_GPIO_OUT_SET, 1u << 25);
}

static void led_off(void)
{
    PUT32(SIO_GPIO_OUT_CLR, 1u << 25);
}


static void uart_init(void)
{
    PUT32(RESETS_RESET_CLR, (1u << 22)); // UART0のリセットを解除
    while (!(GET32(RESETS_RESET_DONE_RW) & (1u << 22)));

    PUT32(UART0_CR_RW, 0x00000000u); // UART初期化
    // ボーレート分周器の設定
    // 水晶発振器(XOSC)使用のため、clk_periの周波数は、100MHz = (100 * 10^6)
    // 通信速度(ボーレート)は、115200 bps に設定
    // 計算方法: clk_periの周波数 / (ボーレート * 16倍)
    // 割った結果の小数部分は、64倍した値を小数ボーレート分周値とする
    // 100000000 / (16 * 115200) = 54.2534
    // 0.2534 * 64 = 16.2176 -> + 0.5 = 16.7176
    PUT32(UART0_IBRD_RW, 54u); // 整数ボーレート分周値
    PUT32(UART0_FBRD_RW, 16u); // 小数ボーレート分周値

    // 0 11 1 0 0 0 0 = (0111 0000) が設定値
    PUT32(UART0_LCR_H_RW, 0x70u);                        // １フレームのデータビット数 8bits, FIFO有効化, パリティビットなし
    PUT32(UART0_CR_RW, (1u << 9) | (1u << 8) | (1u << 0)); // TXE:有効、RXE:有効

    // GPIO0の設定
    PUT32(PADS_BANK0_GPIO0_CLR, (1u << 7) | (1u << 6)); // OD/IE -> disable
    PUT32(PADS_BANK0_GPIO0_SET, 1u << 3);              // Pull up enable
    PUT32(IO_BANK0_GPIO0_CTRL_RW, 2u);                 // UART0_TX

    // GPIO1の設定
    PUT32(PADS_BANK0_GPIO1_SET, 1u << 6); // IE enable
    PUT32(PADS_BANK0_GPIO1_SET, 1u << 3); // Pull up enable
    PUT32(IO_BANK0_GPIO1_CTRL_RW, 2u);    // UART0_RX
}

static void uart_send_char(uint8_t x)
{
    while (GET32(UART0_FR_RW) & (1u << 5));
    PUT32(UART0_DR_RW, x);
}

static void uart_send_str(const char *y)
{
    while (*y != '\0')
    {
        uart_send_char((uint8_t)*y);
        y++;
    }
    // uart_line_break();
}

static void uart_send_dec(int v)
{
    static const uint32_t pow10[10] = {
        1000000000u, 100000000u, 10000000u, 1000000u, 100000u,
        10000u, 1000u, 100u, 10u, 1u
    };
    uint32_t u, d;
    int i, started = 0;

    if (v < 0)
    {
        uart_send_char('-');
        u = (uint32_t)(-(v + 1)) + 1u;
    }
    else
    {
        u = (uint32_t)v;
    }

    for (i = 0; i < 10; i++)
    {
        d = 0u;
        while (u >= pow10[i])          /* 引き算で桁の値を数える */
        {
            u -= pow10[i];
            d++;
        }
        if (d != 0u || started || i == 9)   /* 先頭の0は省き、最後の桁は必ず出す */
        {
            uart_send_char((uint8_t)('0' + d));
            started = 1;
        }
    }
}


// SPI周波数制御関数
// SDカード初期化時のクロックルール(100~400kHz)のため、狙い値を250kHzとする
// SDカード通常時のクロック上限は25MHzのため、狙い値を12.5MHzとする
static void set_spi_baud(int fast)
{
    // SPI周波数 = clk_peri / (CPSDVSR × (1 + SCR))
    // 250,000 = 100,000,000 / (2 x (1 + 199))
    // 12,500,000 = 100,000,000 / (2 x (1 + 3))
    uint32_t cpsdvsr = 2u;
    uint32_t scr     = fast ? 3u : 199u;  // 通常:12.5MHz、初期化:250kHz

    PUT32(SPI1_SSPCR1_RW, 0u);                  // SSE=0
    PUT32(SPI1_SSPCPSR_RW, cpsdvsr);
    PUT32(SPI1_SSPCR0_RW, ((scr << 8) | 7u));   // DSS=8bit, SPO=0, SPH=0 (mode 0)
    PUT32(SPI1_SSPCR1_RW, 1u << 1);             // SSE=1
}

static void spi_hw_init(void)
{
    // GPIO12ピンの入出力設定
    // RWで設定: OD -> 1, IE -> 1, DRIVE -> 4MA, PUE -> 1, SCHMITT -> 1
    PUT32(PADS_BANK0_GPIO12_RW, ((1u << 7) | (1u << 6) | (0x1u << 4) | (1u << 3) | (1u << 1)));
    
    // SPI1ピン設定 (GPIO 10:SCK, 11:MOSI, 12:MISO)
    // FUNCSEL=1 (=SPI)
    PUT32(IO_BANK0_GPIO10_CTRL_RW, 1u);
    PUT32(IO_BANK0_GPIO11_CTRL_RW, 1u);
    PUT32(IO_BANK0_GPIO12_CTRL_RW, (0x2u << 12 | 1u));

    PUT32(SIO_GPIO_OUT_SET, BIT_CS); // GPIO13の値をHighにセット
    PUT32(SIO_GPIO_OE_SET, BIT_CS);  // GPIO13の出力を有効化
    // GPIO13(CS)はSIO(=5)として初期化
    PUT32(IO_BANK0_GPIO13_CTRL_RW, 5u);

    // SD初期化周波数をセット
    set_spi_baud(0);

    delay_ms(2u); // 電源安定化のための待ち時間 - 規定では1ms以上
}

static inline uint8_t spi_xfer(uint8_t data)
{
    // 送信処理
    while (!(GET32(SPI1_SSPSR_RW) & (1u << 1))); // TNF (送信バッファ空き待ち)
    PUT32(SPI1_SSPDR_RW, data); // 送信FIFOの書き込み
    
    // 受信待ち
    while (!(GET32(SPI1_SSPSR_RW) & (1u << 2))); // RNE (受信バッファ入り待ち)
    
    return (uint8_t)GET32(SPI1_SSPDR_RW); // 受信FIFOの読み込み
}

// CS切り替え関数
static void cs_low(void)
{
    PUT32(SIO_GPIO_OUT_CLR, BIT_CS);
}

static void cs_high(void)
{
    PUT32(SIO_GPIO_OUT_SET, BIT_CS);
}

// SDカード一時停止設定
static void sd_deselect(void)
{
    cs_high();
    spi_xfer(0xFFu);
}

// SDカードコマンド層
// 処理待ち関数
static int sd_wait_ready(uint32_t timeout_ms)
{
    uint32_t start = GET32(TIMER_TIMERAWL_RW);
    uint32_t limit = timeout_ms * 1000u;

    do {
        if (spi_xfer(0xFFu) == 0xFFu) return 0;
    } while ((GET32(TIMER_TIMERAWL_RW) - start) < limit);

    return -1;
}

static uint8_t sd_cmd(uint8_t cmd, uint32_t arg, uint8_t crc)
{
    uint8_t r = 0xFFu;

    cs_low();
    if (sd_wait_ready(500u) != 0) return 0xFFu;

    spi_xfer(0x40 | cmd);  // 0x40はホストからカードへ送信の意味
    // 引数は MSB(上位バイト)から順に送る(SDカードの規定)
    spi_xfer((uint8_t)(arg >> 24));
    spi_xfer((uint8_t)(arg >> 16));
    spi_xfer((uint8_t)(arg >> 8));
    spi_xfer((uint8_t)arg);
    spi_xfer(crc);

    for (int i = 0; i < 10; i++)
    {
        r = spi_xfer(0xFFu);
        if (!(r & 0x80u)) break;
    }

    return r;
}

// token処理待ち関数
static uint8_t sd_wait_token(uint32_t timeout_ms)
{
    uint32_t start = GET32(TIMER_TIMERAWL_RW);
    uint32_t limit = timeout_ms * 1000u;
    uint8_t r;

    do {
        r = spi_xfer(0xFFu);
        if (r != 0xFFu) return r;
    } while ((GET32(TIMER_TIMERAWL_RW) - start) < limit);

    return 0xFFu;
}

// CMD12: 連続読み出しの停止
static int sd_stop_transmission(void)
{
    uint8_t r, status;
    int i;

    spi_xfer(0x40u | 12u);
    spi_xfer(0x00u);
    spi_xfer(0x00u);
    spi_xfer(0x00u);
    spi_xfer(0x00u);
    spi_xfer(0x01u);  // ダミーCRC + ストップビット

    for (i = 0; i < 17; i++)
    {
        spi_xfer(0xFFu);  // CMD12直後のスタッフバイトを読み捨て
    }

    if (sd_wait_ready(500u) != 0) return -1;  // ビジー解除待ち
    sd_deselect();

    // 状態確認: CMD13 の応答は R1 + 状態1バイトで、両方 0x00 なら正常
    r = sd_cmd(13, 0, 0x01);
    status = spi_xfer(0xFFu);
    sd_deselect();

    if (r != 0x00u || status != 0x00u) return -2;  // R1にエラービットが立っている

    return 0;
}

// SD初期化
int sd_init(void)
{
    uint8_t r, r7[4], ocr[4];
    uint32_t hcs = 0, start;
    int i;

    spi_hw_init();
    sdhc = 0;  // カードがSDHCかどうかを判定するための変数

    // CS=Highのまま、80(正確には74) クロック以上
    // 8bit x 10回 = 80
    cs_high();
    for (i = 0; i < 10; i++)
    {
        spi_xfer(0xFFu);
    }

    // CMD0: ソフトウェアリセット -> アイドル状態(0x01)を確認
    for (i = 0; i < 3; i++)
    {
        r = sd_cmd(0, 0, 0x95);  // CMD0のCRC値は固定
        sd_deselect();
        if (r == 0x01) break;
    }
    if (r != 0x01) return -1;

    // CMD8: 電圧確認(SD v2 か v1 かの判別)
    r = sd_cmd(8, 0x1AA, 0x87);  // CMD8のCRC値は固定
    if (r == 0x01)
    {
        for (i = 0; i < 4; i++)
        {
            r7[i] = spi_xfer(0xFFu);
        }

        sd_deselect();

        if (r7[2] != 0x01 || r7[3] != 0xAA)
        {
            return -2;
        }

        hcs = 0x40000000u;  // HCS=1
    }
    else if (!(r & 0x80u) && (r & 0x04u))
    {
        sd_deselect();
    }
    else
    {
        sd_deselect();
        return -2;
    }

    // ACMD41: 初期化完了(R1=0x00)まで繰り返す
    start = GET32(TIMER_TIMERAWL_RW);
    r = 0xFFu;
    
    do {
        r = sd_cmd(55, 0, 0x01);  // CRC値はダミー（下位ビットの１はストップビットで必須のため）
        sd_deselect();
        if (r > 0x01) continue;

        r = sd_cmd(41, hcs, 0x01);
        sd_deselect();
        if (r == 0x00) break;
    } while ((GET32(TIMER_TIMERAWL_RW) - start) < 1500000u);  // 1.5秒待ち

    if (r != 0x00) return -3;

    // CMD58: OCR 読み出し -> CCS で SDHC 判定
    if (hcs)
    {
        r = sd_cmd(58, 0, 0x01);
        if (r != 0x00)
        {
            sd_deselect();
            return -4;
        }

        for (i = 0; i < 4; i++)
        {
            ocr[i] = spi_xfer(0xFFu);
        }
        sd_deselect();
        sdhc = (ocr[0] & 0x40) ? 1 : 0;
    }

    // 非SDHCはブロック長さを 512 に固定
    if (!sdhc)
    {
        r = sd_cmd(16, 512, 0x01);
        sd_deselect();
        if (r != 0x00) return -5;
    }

    // DEBUG
    uart_send_str("[DEBUG] sd init success !\r\n\n");

    set_spi_baud(1);

    return 0;
}

// 1ブロック(512bytes)読み出し関数(CMD17)
// lba = 論理ブロック番号
int read_block_sd(uint32_t lba, uint8_t *buf)
{
    uint32_t addr = sdhc ? lba : lba * 512u;
    int i;

    if (sd_cmd(17, addr, 0x01) != 0x00)
    {
        sd_deselect();
        return -1;
    }

    // データトークン 0xFE を待つ
    if (sd_wait_token(100u) != 0xFE)
    {
        sd_deselect();
        return -2;
    }

    for (i = 0; i < 512; i++)
    {
        buf[i] = spi_xfer(0xFFu);
    }
    spi_xfer(0xFFu);
    spi_xfer(0xFFu);

    sd_deselect();
    return 0;
}

// 1ブロック(512bytes)書き込み関数(CMD24)
int write_block_sd(uint32_t lba, const uint8_t *buf)
{
    uint32_t addr = sdhc ? lba : lba * 512u;
    uint8_t r;
    int i;

    if (sd_cmd(24, addr, 0x01) != 0x00)
    {
        sd_deselect();
        return -1;
    }

    spi_xfer(0xFFu);  // 1バイト空け
    spi_xfer(0xFEu);  // スタートトークン

    for (i = 0; i < 512; i++)
    {
        spi_xfer(buf[i]);
    }

    spi_xfer(0xFFu);  // ダミーCRC
    spi_xfer(0xFFu);

    r = spi_xfer(0xFFu);  // データレスポンス: xxx00101 なら受理
    if ((r & 0x1F) != 0x05)
    {
        sd_deselect();
        return -2;
    }

    if (sd_wait_ready(500u) != 0)  // 書き込み完了待ち
    {
        sd_deselect();
        return -3;
    }

    sd_deselect();
    return 0;
}

// 読み出しリトライ
static int read_retry(uint32_t lba, uint8_t *buf)
{
    int rc = 1;
    int n;

    for (n = 0; n < 3; n++)
    {
        rc = read_block_sd(lba, buf);
        if (rc == 0) return 0;
        delay_ms(1u);
    }
    return rc;
}

// 連続ブロック読み出し(CMD18)
static int read_blocks_sd(uint32_t lba, uint8_t *buf, uint32_t count)
{
    uint32_t addr = sdhc ? lba : lba * 512u;
    uint32_t b;
    uint8_t *p = buf;
    int i, rc = 0, stop;

    if (count == 0) return 0;

    if (sd_cmd(18, addr, 0x01) != 0x00)
    {
        sd_deselect();
        return -1;
    }

    for (b = 0; b < count; b++)
    {
        if (sd_wait_token(100u) != 0xFEu)  // データトークン待ち
        {
            rc = -2;
            break;
        }

        for (i = 0; i < 512; i++)
        {
            *p++ = spi_xfer(0xFFu);
        }
        spi_xfer(0xFFu);    // CRC 2バイト破棄
        spi_xfer(0xFFu);
    }

    stop = sd_stop_transmission();      // エラー時も必ず停止させる
    sd_deselect();

    if (rc != 0) return rc;
    if (stop != 0) return -3;

    return 0;
}

// 連続ブロック書き込み(CMD25)
static int write_blocks_sd(uint32_t lba, const uint8_t *buf, uint32_t count)
{
    uint32_t addr = sdhc ? lba : lba * 512u;
    uint32_t b;
    const uint8_t *p = buf;
    uint8_t r;
    int i, rc = 0;

    if (count == 0) return 0;

    // // 事前消去(AMD23) 任意の高速化のため、必要に応じて使い分けのこと
    // sd_cmd(55, 0, 0x01);
    // sd_deselect();
    // sd_cmd(23, count, 0x01);
    // sd_deselect();

    if (sd_cmd(25, addr, 0x01) != 0x00)
    {
        sd_deselect();
        return -1;
    }

    for (b = 0; b < count; b++)
    {
        spi_xfer(0xFFu);  // 1バイト空け
        spi_xfer(0xFCu);  // 連続書き込み用スタートトークン

        for (i = 0; i < 512; i++)
        {
            spi_xfer(*p++);
        }
        spi_xfer(0xFFu);  // ダミーCRC
        spi_xfer(0xFFu);

        r = spi_xfer(0xFFu);  // データレスポンス: xxx00101 なら受理
        if ((r & 0x1Fu) != 0x05u)
        {
            rc = -2;
            break;
        }

        if (sd_wait_ready(500u) != 0)  // カード内部の書き込み完了待ち
        {
            rc = -3;
            break;
        }
    }

    // 終了処理: ストップトークン 0xFD を送る（エラー時も必ず送る）
    spi_xfer(0xFFu);
    spi_xfer(0xFDu);
    spi_xfer(0xFFu);  // ビジー信号が出るまでの1バイト空け

    if (sd_wait_ready(500u) != 0)
    {
        if (rc == 0) rc = -4;
    }

    sd_deselect();
    return rc;
}


/* ===== テストデータ ===== */

/* seed ごとに異なる擬似乱数パターンを作る(同じ値の繰り返しだと書き込みミスを見逃すため) */
static void fill_pattern(uint8_t *buf, uint32_t len, uint32_t seed)
{
    uint32_t x = seed;
    uint32_t i;

    for (i = 0; i < len; i++)
    {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

static int compare(const uint8_t *a, const uint8_t *b, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++)
    {
        if (a[i] != b[i]) return -1;
    }
    return 0;
}

static uint32_t t_prev;

static void step(const char *name)
{
    uint32_t now = GET32(TIMER_TIMERAWL_RW);

    uart_send_str(name);
    uart_send_str(" +");
    uart_send_dec((int)(now - t_prev));  // 前のステップからの経過(us)
    uart_send_str("us\r\n\n");
    t_prev = GET32(TIMER_TIMERAWL_RW);
}

/* ===== テスト本体 ===== */

/* 戻り値: 0=成功、それ以外=失敗したステップ番号 */
static int run_tests(void)
{
    uint32_t i;

    /* --- テスト1: 単一ブロック(CMD24 / CMD17) --- */
    fill_pattern(wbuf, 512u, 0x1111u);

    step("single write");
    test_rc = write_block_sd(TEST_LBA, wbuf);
    if (test_rc != 0) return 3;
    // DEBUG
    uart_send_str("[DEBUG] single-block write success !\r\n\n");

    for (i = 0; i < 512u; i++) rbuf[i] = 0;             /* 読み戻し前に消しておく */

    step("single read");
    test_rc = read_block_sd(TEST_LBA, rbuf);
    if (test_rc != 0) return 4;
    // DEBUG
    uart_send_str("[DEBUG] single-block read success !\r\n\n");

    if (compare(wbuf, rbuf, 512u) != 0) return 5;

    /* --- テスト2: 連続ブロック(CMD25 / CMD18) --- */
    fill_pattern(wbuf, TEST_BYTES, 0x2222u);

    step("multi write");
    test_rc = write_blocks_sd(TEST_LBA, wbuf, TEST_BLOCKS);
    if (test_rc != 0) return 6;
    // DEBUG
    uart_send_str("[DEBUG] multi-block write success !\r\n\n");

    for (i = 0; i < TEST_BYTES; i++) rbuf[i] = 0;

    step("multi read");
    test_rc = read_blocks_sd(TEST_LBA, rbuf, TEST_BLOCKS);
    if (test_rc != 0) return 7;
    // DEBUG
    uart_send_str("[DEBUG] multi-block read success !\r\n\n");

    if (compare(wbuf, rbuf, TEST_BYTES) != 0) return 8;

    return 0;
}

/* 戻り値: 0=成功、それ以外=失敗したステップ番号
 *   1: sd_init 失敗      2: バックアップの読み出し失敗
 *   3: 単一書き込み失敗  4: 単一読み出し失敗  5: 単一の内容不一致
 *   6: 連続書き込み失敗  7: 連続読み出し失敗  8: 連続の内容不一致
 *   9: 元の内容の復元に失敗 */
int sd_write_test(void)
{
    int result;

    t_prev = GET32(TIMER_TIMERAWL_RW);
    
    step("init");
    test_rc = sd_init();
    if (test_rc != 0) return 1;

    step("backup read");
    /* 元の内容をバックアップ */
    test_rc = read_blocks_sd(TEST_LBA, orig, TEST_BLOCKS);
    if (test_rc != 0)
    {
        uart_send_str("[DEBUG] backup read failed, rc=");
        uart_send_dec(test_rc);
        uart_line_break();
        return 2;
    }

    result = run_tests();

    /* 成否にかかわらず、元の内容に戻す */
    test_rc = write_blocks_sd(TEST_LBA, orig, TEST_BLOCKS);
    if (test_rc == 0)
    {
        test_rc = read_blocks_2_sd(TEST_LBA, rbuf, TEST_BLOCKS);
        if (test_rc == 0 && compare(orig, rbuf, TEST_BYTES) != 0) test_rc = -100;
    }
    if (test_rc != 0 && result == 0) result = 9;

    return result;
}

/* ===== 結果表示 ===== */

/* 成功: LED点灯のまま / 失敗: ステップ番号の回数だけ点滅して1秒休む、を繰り返す */
static void report(int code)
{
    int i;

    if (code == 0)
    {
        led_on();
        for (;;) {}
    }

    for (;;)
    {
        for (i = 0; i < code; i++)
        {
            led_on();  delay_ms(200u);
            led_off(); delay_ms(200u);
        }
        delay_ms(1000u);
    }
}


int sd_spi(void)
{
    int code;

    reset_subsys();
    clock_init();
    led_init();
    uart_init();

    code = sd_write_test();
    report(code);

    return 0;
}

//----------------------------------------------------------------------------
//
// Copyright (c) 2026 grekichi
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
// OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
// ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
// OTHER DEALINGS IN THE SOFTWARE.
//
//----------------------------------------------------------------------------
