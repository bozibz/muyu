// SPDX-License-Identifier: Apache-2.0
// NT36532E host-download protocol over an abstract SPI transport. Register facts follow the study of the
// Linux nt36532e driver (no code copied); see NOTICE. No board addresses or clocks here.
#ifndef NVT_PROTOCOL_H
#define NVT_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define NVT_TRANSFER_LEN            (63 * 1024)
#define NVT_THP_HEADER_LEN          257
#define NVT_THP_PAYLOAD_LEN         5160
#define NVT_THP_FRAME_LEN           (NVT_THP_HEADER_LEN + NVT_THP_PAYLOAD_LEN)
#define NVT_THP_PEN_PAYLOAD_LEN     5176
#define NVT_THP_PEN_FRAME_LEN       (NVT_THP_HEADER_LEN + NVT_THP_PEN_PAYLOAD_LEN)
#define NVT_THP_MATRIX_OFFSET       (NVT_THP_HEADER_LEN + 0x40)
#define NVT_MATRIX_NODES            (40 * 60)
#define NVT_MAX_PARTITIONS          64
#define NVT_READ_MAX                8192

#define NVT_CMD_STYLUS              0x04u
#define NVT_CMD_IDLE_BASELINE       0x19u
#define NVT_CMD_SCAN_MODE           0x01u
#define NVT_CMD_HIGH_RESPONSE       0x0fu
#define NVT_STYLUS_DISABLE          0x0000u
#define NVT_STYLUS_ENABLE           0x0001u
#define NVT_IDLE_BASELINE_UPDATE    0x0001u
#define NVT_SCAN_MODE_ACTIVE        0x0001u
#define NVT_SCAN_MODE_ACTIVE_DOZE   0x0002u

#define NVT_RESET_STATE_INIT        0xa0u
#define NVT_RESET_STATE_CALIBRATED  0xa3u
#define NVT_RESET_STATE_MAX         0xafu
#define NVT_CAL_WAIT_POLLS          50u

#define NVT_ERR_BUS                 (-5)
#define NVT_ERR_PARAM               (-22)
#define NVT_ERR_FW                  (-8)
#define NVT_ERR_CHIP                (-19)
#define NVT_ERR_TIMEOUT             (-110)

// Transport: full-duplex SPI mode 0, one transfer, chip select held for the whole transfer. rx may alias nothing.
struct nvt_bus {
    void *ctx;
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void (*delay_ms)(void *ctx, unsigned ms);
};

struct nvt_reg {
    uint32_t addr;
    uint8_t mask;
};

struct nvt_map {
    const char *name;
    uint32_t event_buf;
    uint32_t boot_rdy;
    uint32_t tx_auto_copy_en;
    uint32_t spi_dma_tx_info;
    uint32_t ilm_des;
    uint32_t ilm_length;
    uint32_t dlm_des;
    uint32_t dlm_length;
    uint32_t g_ilm_checksum;
    uint32_t g_dlm_checksum;
    uint32_t r_ilm_checksum;
    uint32_t r_dlm_checksum;
    uint32_t bld_ilm_dlm_crc;
    struct nvt_reg enb_casc;
};

struct nvt_chip {
    const struct nvt_bus *bus;
    uint8_t *scratch;                 // transmit buffer: caller supplied, at least NVT_TRANSFER_LEN + 8 bytes
    uint8_t *rxbuf;                   // receive buffer: caller supplied, at least NVT_READ_MAX + 2 bytes
    const struct nvt_map *map;
    uint32_t chip_ver_trim;
    uint32_t swrst_sif;
    int cascade;                      // cascade variant selected by ENB_CASC_REG
    int hw_crc_len;                   // 3: 3-byte HW CRC bank (NT36532 family)
    uint8_t id[6];
    // Download diagnostics (what the last nvt_download_firmware attempt was doing when it stopped).
    // Stage: 1 reset, 2 crc setup, 3 auto-copy enable, 4 firmware write, 5 auto-copy wait,
    //        6 crc enable, 7 boot ready, 8 reset-state check.
    unsigned dl_attempt;
    unsigned dl_stage;
    int dl_rc;                        // result of the failing stage
    uint8_t dl_wait_value;            // last value read while waiting for auto copy to finish
    uint8_t dl_reset_state[5];        // last bytes read from the reset-complete event
    unsigned dl_polls;                // polls spent in the failing wait
    // Bootloader CRC state read back after a failed download (nvt_read_bld_hw_crc of the vendor driver).
    uint8_t crc_flags;                // bit2 crc_done, bit0 ilm ok, bit1 dlm ok
    uint32_t crc_bin[2];
    uint32_t crc_golden[2];
    uint32_t crc_result[2];
    int crc_valid;
    // SRAM read-back after a failed download: 1 = the 32 bytes read match the firmware image.
    // [0] ILM start, [1] ILM end, [2] DLM start.
    int sram_valid;
    uint8_t sram_ok[3];
    int32_t sram_first_bad[2];        // full read-back of ILM/DLM: first differing byte offset (-1 none)
    // Differing byte count and CRC of the read-back words (same algorithm as the image CRC).
    uint32_t sram_bad[2];
    uint32_t sram_crc[2];
    unsigned reset_retries;           // reset-state polls before giving up (0 = vendor's 10); one poll every 10 ms
    // Tracks dirty prefix of scratch[] so pure-read TX dummy tails do not re-zero 5+ KiB every frame.
    int scratch_zeroed;
    size_t scratch_dirty;
    // Cached NT36532E page register (addr >> 7) so steady-state nvt_read_frame() skips redundant 0xff page writes.
    uint32_t cur_page;
    int page_valid;
    unsigned page_writes;
};

struct nvt_fw_partition {
    char name[12];
    uint32_t bin_addr;
    uint32_t sram_addr;
    uint32_t size;
    uint32_t crc;
};

struct nvt_fw {
    const uint8_t *data;
    size_t size;
    unsigned count;                   // partitions
    int cascade_2nd_header;
    struct nvt_fw_partition part[NVT_MAX_PARTITIONS];
};

// Read the bootloader's CRC flags and golden/result checksums (the vendor driver prints these on failure).
int nvt_read_bld_crc(struct nvt_chip *c, const struct nvt_fw *fw);
// Compare small windows of the downloaded ILM/DLM in SRAM with the image (integrity check of bulk transfers).
int nvt_verify_sram(struct nvt_chip *c, const struct nvt_fw *fw);

// Host-side CRC used for ILM/DLM (word-wise CRC-32, polynomial 0x04c11db7, covers (size+4)/4 words).
uint32_t nvt_crc32_words(const uint8_t *data, size_t len, size_t avail);   // bytes beyond avail read as 0

int nvt_write(struct nvt_chip *c, uint32_t addr, const uint8_t *data, size_t len);   // sets the page first
int nvt_read(struct nvt_chip *c, uint32_t addr, uint8_t *out, size_t len);
int nvt_write_byte(struct nvt_chip *c, uint32_t addr, uint8_t value);
int nvt_set_page(struct nvt_chip *c, uint32_t addr);
void nvt_invalidate_page(struct nvt_chip *c);

int nvt_fw_parse(struct nvt_fw *fw, const uint8_t *data, size_t size);
// Bootloader reset, read the trim id and select the NT36532 / NT36532E memory map.
int nvt_identify(struct nvt_chip *c);
// Bring-up override for the memory map nvt_identify() selected. A part still in its ROM answers the
// ENB_CASC read with 0, which looks like "cascade" no matter what the board has, and the two maps differ
// in exactly one place that matters before a download: the event buffer (0x11C400 vs 0x125800), where the
// download's CRC-enable and reset-state handshake live. Retrying a failed download with the other map is
// what tells the two apart; nothing else here depends on it.
void nvt_use_map(struct nvt_chip *c, int nt36532e, int cascade);
// Full host download with HW CRC and boot-ready handshake; returns 0 once the IC reports reset state >= 0xa0.
int nvt_download_firmware(struct nvt_chip *c, const struct nvt_fw *fw);
// Read one THP frame (NVT_THP_FRAME_LEN bytes) from the event buffer.
int nvt_read_frame(struct nvt_chip *c, uint8_t *frame);
// frame_bytes is the caller's allocated frame length, including the index byte.
// Only the legacy and the o81 E-cascade layouts fit this protocol. The caller
// must validate the poll record before selecting the latter.
int nvt_read_frame_sized(struct nvt_chip *c, uint8_t *frame, size_t frame_bytes);
// Probe the o81 poll record and restore the event page. Success returns 5176
// payload bytes. Unsupported layouts and bus errors leave the result zero.
int nvt_pen_poll_length(struct nvt_chip *c, uint16_t *payload_bytes);
// Select M80p (1) or P81c (2) after stylus enable. This is a separate
// mailbox transaction, not a replacement for the 0xbf stylus command.
int nvt_set_pen_switch(struct nvt_chip *c, unsigned model);
// Extract the 40x60 int16 touch matrix and header fields from a frame.
void nvt_frame_matrix(const uint8_t *frame, int16_t *matrix);
unsigned nvt_frame_type(const uint8_t *frame);
unsigned nvt_frame_counter(const uint8_t *frame);

// After the download (mirrors the Linux boot flow): firmware info, idle-baseline update, doze delay, doze mode.
#define NVT_EVENT_HOST_CMD          0x50
#define NVT_EVENT_FWINFO            0x78
#define NVT_DOZE_DELAY_ADDR         0x113718

struct nvt_fw_info {
    uint8_t fw_ver;
    uint8_t fw_type;
    uint8_t x_num;
    uint8_t y_num;
    uint16_t abs_x_max;
    uint16_t abs_y_max;
    uint16_t pid;
    int defaulted;                    // info block was inconsistent after retries
};

struct nvt_idle_cfg {
    int doze_enable;          // 1: stylus-off (when !pen_enabled), 0x19=baseline_value, 0x01=2; 0: rollback active mode
    int pen_enabled;          // 0: send 0x04=0 BEFORE finger idle setup; 1: leave stylus scanning enabled
    uint16_t baseline_value;  // NVT_IDLE_BASELINE_UPDATE (1) for NT36532E stock/s8e idle baseline update
    uint16_t doze_delay;      // 0: skip raw 0x113718 DLM poke (default on muyu o81); >0: opt-in write
    unsigned cal_polls;       // 0 = default NVT_CAL_WAIT_POLLS (50 x 10 ms)
};

struct nvt_idle_result {
    int cal_rc;               // 0 when calibrated (0xa3..0xaf), NVT_ERR_TIMEOUT, or NVT_ERR_BUS
    uint8_t cal_state;        // last reset_state byte observed during calibration wait
    int stylus_rc;            // 0 when ok or skipped, else NVT_ERR_*
    int baseline_rc;          // 0 when ok, else NVT_ERR_*
    int doze_delay_rc;        // 0 when ok or skipped, else NVT_ERR_*
    int scan_rc;              // 0 when ok, else NVT_ERR_*
};

int nvt_get_fw_info(struct nvt_chip *c, struct nvt_fw_info *info);
// Wait for firmware calibration (reset state 0xa3..0xaf, up to max_polls x 10 ms; 0 = NVT_CAL_WAIT_POLLS).
int nvt_wait_calibrated(struct nvt_chip *c, unsigned max_polls, uint8_t *out_state);
// Host command {0xbf, cmd, 0, lo, hi} at the event buffer; firmware clears first byte when taken.
int nvt_set_custom_cmd(struct nvt_chip *c, uint8_t cmd, uint16_t value);
// Non-stalling runtime variant: skips unconditional 35+20 ms sleeps by polling the mailbox clear in 1 ms steps.
int nvt_set_custom_cmd_fast(struct nvt_chip *c, uint8_t cmd, uint16_t value);
int nvt_set_doze_delay(struct nvt_chip *c, uint16_t value);
// Post-download calibration wait and host command setup (0x04=0 -> 0x19=1 -> 0x01=2); returns 0 or first NVT_ERR_BUS.
int nvt_configure_idle(struct nvt_chip *c, const struct nvt_idle_cfg *cfg, struct nvt_idle_result *res);
int nvt_start_scanning(struct nvt_chip *c, struct nvt_fw_info *info);
// A frame is announced by a 64-byte window of its THP header (frame[NVT_THP_HEADER_LEN..+64)): cheap to read,
// carrying integrity words, counter, type and payload data type (+0x38), so the full 5 KB frame is only read when new.
#define NVT_THP_PEEK_LEN            64
#define NVT_THP_DATA_TYPE           0x38u
#define NVT_DATA_TYPE_AUX           0x1du   // Focus Pen / non-matrix 240 Hz auxiliary frame; isolated from finger THP

// Read-only picture of what the controller is doing right now (bring-up diagnostics, no side effects).
// Useful before nvt_identify() as much as after it: a part running firmware has already filled the event
// buffer with THP frames, while a ROM bootloader waiting for download shows reset_state[0] in 0xa0..0xaf.
// Before identification the NT36532E event buffer is assumed; nvt_identify() then selects the real one.
struct nvt_boot_state {
    uint8_t head[16];                   // event+0x00: frame bytes 0..15
    uint8_t host_cmd[8];                // event+0x50: first byte is cleared when firmware takes a command
    uint8_t reset_state[5];             // event+0x60: 0xa0..0xaf = bootloader ready for a firmware download
    uint8_t fw_info[16];                // event+0x78: [0]+[1]==0xff once firmware has filled it in
    uint8_t hdr[NVT_THP_PEEK_LEN];      // event+0x100: the window nvt_peek_frame_header() reads
    // One byte earlier: frame[0] is the read command's zero offset byte.
    uint8_t hdr_alt[NVT_THP_PEEK_LEN];
};

int nvt_boot_state(struct nvt_chip *c, struct nvt_boot_state *out);
// Header integrity of a THP frame: the CRC/marker words at header+4/+8 and their complements at +12/+16.
int nvt_frame_header_valid(const uint8_t *frame);
int nvt_peek_frame_header(struct nvt_chip *c, uint8_t *hdr);   // hdr: NVT_THP_PEEK_LEN bytes
int nvt_peek_valid(const uint8_t *hdr);
unsigned nvt_peek_counter(const uint8_t *hdr);
unsigned nvt_peek_type(const uint8_t *hdr);
unsigned nvt_peek_data_type(const uint8_t *hdr);
unsigned nvt_frame_data_type(const uint8_t *frame);

static inline int nvt_data_type_is_aux(unsigned data_type)
{
    return data_type == NVT_DATA_TYPE_AUX;
}

#define NVT_THP_TYPE_BASELINE       2u
#define NVT_THP_TYPE_DIFF_ALT       3u
#define NVT_THP_TYPE_DIFF           4u

static inline int nvt_frame_type_valid(unsigned type)
{
    return type == NVT_THP_TYPE_BASELINE ||
           type == NVT_THP_TYPE_DIFF_ALT ||
           type == NVT_THP_TYPE_DIFF;
}

#endif
