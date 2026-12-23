/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _NOVATEK_N9Z_H
#define _NOVATEK_N9Z_H

#include <linux/bitmap.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_connector.h>
#include <drm/drm_panel.h>

struct gpio_desc;
struct input_dev;
struct spi_device;
struct device;

#define NVT_ROWS		50
#define NVT_COLS		32
#define NVT_NODE_COUNT		(NVT_ROWS * NVT_COLS)

#define NVT_FRAME_PREAMBLE	2
#define NVT_FRAME_STATUS_BYTES	4
#define NVT_FRAME_NODE_OFFSET	(NVT_FRAME_PREAMBLE + NVT_FRAME_STATUS_BYTES)
#define NVT_FRAME_NODES		(NVT_NODE_COUNT - NVT_FRAME_STATUS_BYTES / 2)
#define NVT_FRAME_LEN		0xC83

#define NVT_CMD_GET_FRAME	0x20
#define NVT_PAGE_WRITE		0xFF

#define NVT_FRAME_MAX_LEN	(0xCB6 + 3)

#define NVT_PEN_SYNC0		0xa5
#define NVT_PEN_SYNC1		0x5a
#define NVT_PEN_SYNC_LEN	4

#define NVT_PEN_NODE_OFFSET	(NVT_FRAME_NODE_OFFSET + NVT_PEN_SYNC_LEN + 2)
#define NVT_PEN_X_BASE		797
#define NVT_PEN_X_ZONES		6
#define NVT_PEN_X_LINES		32
#define NVT_PEN_Y_BASE0		989
#define NVT_PEN_Y_BASE1		1381
#define NVT_PEN_Y_PHASES	4
#define NVT_PEN_Y_SLOTS		50
#define NVT_PEN_Y_STRIDE	4

#define NVT_PEN_NODE_MAX	(NVT_PEN_Y_BASE1 + NVT_PEN_Y_PHASES - 1 + \
				 (NVT_PEN_Y_SLOTS - 1) * NVT_PEN_Y_STRIDE)
#define NVT_PEN_FRAME_LEN	(NVT_PEN_NODE_OFFSET + (NVT_PEN_NODE_MAX + 1) * 2)

#define NVT_PEN_RELEASE_MS	100

#define NVT_PEN_RAW_PRESSURE_MAX	0x4000
#define NVT_PEN_PRESSURE_MAX		4095

#define NVT_PEN_JUMP_LIMIT	(300 * NVT_COORD_SCALE)

#define NVT_PEN_FLOOR_MARGIN	20
#define NVT_PEN_AMP_ENTER	220
#define NVT_PEN_AMP_HOLD	140
#define NVT_PEN_HOVER_LOST_FRAMES	2
#define NVT_PEN_LOST_FRAMES	4

#define NVT_PEN_TIP_DOWN_MIN	15
#define NVT_PEN_TIP_UP_MAX	10

#define NVT_SPI_DOWNLOAD_HZ	9600000
#define NVT_SPI_FRAME_HZ	19200000
#define NVT_SPI_FAIL_LIMIT	3

#define NVT_SW_RESET_ADDR	0x3F0FE
#define NVT_SW_RESET_IDLE	0xAA
#define NVT_BOOTLOADER_ENTER	0x69

#define NVT_NODE_BASELINE	0x8000
#define NVT_MAX_TOUCH		10
#define NVT_TRACK_DIST		8

#define NVT_LIFT_HOLD_FRAMES	48

#define NVT_LAND_AREA		4

#define NVT_CENTROID_BITS	8
#define NVT_CENTROID_ONE	(1 << NVT_CENTROID_BITS)

#define NVT_COORD_SCALE		8
#define NVT_MAJOR_MAX		(255 * NVT_COORD_SCALE)
#define NVT_ORIENTATION_MAX	1571
#define NVT_DEFAULT_WIDTH	1600
#define NVT_DEFAULT_HEIGHT	2560

#define NVT_PALM_LOCK_MS	300

#define NVT_AFE_WINDOW		0x1000
#define NVT_AFE_VALID_PCT	70

#define NVT_AFE_LOST_FRAMES	4
#define NVT_BAD_FRAME_LIMIT	32
#define NVT_SETTLE_MAX_MS	10000
#define NVT_AFE_POLL_TRIES	25
#define NVT_AFE_POLL_MS		20
#define NVT_INIT_RETRIES	3
#define NVT_INIT_RETRY_MS	200

#define NVT_FW_TX_BLOCK		0x13FD
#define NVT_FW_SEG_MAX		16
#define NVT_FW_MAX_SIZE		0x30000
#define NVT_REG_TX_AUTO_COPY	0x3F7E8
#define NVT_REG_BOOT_READY	0x3F10D
#define NVT_REG_BLD_CRC_EN	0x3F30E
#define NVT_REG_CMD		0x2FE50
#define NVT_REG_FW_STAMP	0x2FE77
#define NVT_REG_FW_STATUS	0x2FE60

#define NVT_FW_CMD_FORCE_IDLE	0x15
#define NVT_FW_CMD_STYLUS_STATUS	0xC2
#define NVT_FW_CMD_STYLUS_PARAM		0xCA
#define NVT_FW_CMD_STYLUS_CFG		0x2A
#define NVT_FW_CMD_AFE_MODE		0x1D
#define NVT_FW_CMD_KEEPALIVE		0x3B
#define NVT_FW_HANDSHAKE		0xBB
#define NVT_FW_CMD_RETRIES		5
#define NVT_STYLUS_CMD_DISABLE		0x00
#define NVT_STYLUS_CMD_ENABLE		0x01
#define NVT_STYLUS_CMD_STATUS		0x02
#define NVT_STYLUS_PARAM_FREQ		0x00
#define NVT_STYLUS_PARAM_ID		0x04
#define NVT_STYLUS_PARAM_PRESS		0x05
#define NVT_REG_FW_DMA_INFO	0x3F7F1
#define NVT_FW_START_CMD	0xAE

struct nvt_contact {
	bool used;
	int id;
	int x;
	int y;
	int row;
	int col;
	int area;
	int support;
	int pressure;
	int major;
	int minor;
	int orientation;
	bool eccentric;
};

struct nvt_smooth {
	bool valid;
	s32 x;
	s32 y;
	s32 major;
	s32 minor;
	int orientation;
	unsigned int area_ref;
	unsigned int lift_frames;
};

struct nvt_fw_seg {
	u32 bin_off;
	u32 sram;
	u32 size;
	u32 crc;
};

struct nvt_data {
	struct spi_device *spi;
	struct input_dev *input;
	struct input_dev *pen_input;
	struct gpio_desc *reset_gpio;

	u8 *tx_buf;
	u8 *rx_buf;
	struct mutex frame_lock;
	u8 frame_snapshot[NVT_FRAME_MAX_LEN];
	unsigned int frame_snapshot_len;
	u64 frame_seq;
	s16 delta[NVT_NODE_COUNT];
	u16 stack[NVT_NODE_COUNT];
	unsigned long visited[BITS_TO_LONGS(NVT_NODE_COUNT)];
	u16 baseline[NVT_FRAME_NODES];
	u32 baseline_acc[NVT_FRAME_NODES];
	unsigned int baseline_frames;
	bool baseline_ready;
	unsigned long baseline_hold[BITS_TO_LONGS(NVT_NODE_COUNT)];
	struct nvt_contact prev[NVT_MAX_TOUCH];
	struct nvt_smooth smooth[NVT_MAX_TOUCH];
	unsigned int next_id;
	bool touch_active;
	u32 x_max;
	u32 y_max;
	enum drm_panel_orientation orientation;

	bool pen_active;
	bool pen_in_range;
	bool pen_filter_valid;
	int pen_x;
	int pen_y;
	unsigned long pen_last;
	unsigned int pen_lost_frames;
	s32 pen_filt_x_q8;
	s32 pen_filt_y_q8;
	s32 pen_speed_q8;

	unsigned int pen_pressure;
	bool pen_tip_down;
	bool pen_eraser;

	bool palm_blob_seen;
	unsigned long palm_lock_until;

	struct delayed_work pen_cmd_work;
	u8 pen_stamp;
	unsigned int pen_enable_applied;
	unsigned int pen_status_applied;
	unsigned int pen_freq_applied;
	unsigned int pen_id_applied;
	unsigned long pen_heartbeat_until;

	struct drm_panel_follower follower;
	struct mutex power_lock;
	struct delayed_work resume_work;
	struct delayed_work spi_fallback_work;
	bool panel_on;
	bool afe_ready;
	bool gesture_active;
	bool irq_enabled;
	bool reinit_pending;
	bool spi_boosted;
	bool spi_boost_disabled;
	unsigned int spi_fail_streak;
	unsigned int bad_frames;
	unsigned int dead_frames;
	unsigned long bad_since;
	unsigned int init_retries;
};

int nvt_send_fw_cmd(struct nvt_data *ts, u8 cmd, u8 subcmd, u8 arg0, u8 arg1);
int nvt_page_write(struct spi_device *spi, u32 addr);
int nvt_write(struct spi_device *spi, u32 addr, u8 val);
int nvt_read(struct spi_device *spi, u32 addr, u8 *buf, size_t len);
int nvt_write_buf(struct spi_device *spi, u32 addr,
		  const u8 *data, size_t len);
int nvt_write_u24(struct spi_device *spi, u32 addr, u32 val);
int nvt_write_u32(struct spi_device *spi, u32 addr, u32 val);
int nvt_read_frame(struct nvt_data *ts);

int nvt_hw_init(struct nvt_data *ts);

void nvt_logical_size(const struct nvt_data *ts, u32 *width, u32 *height);
bool nvt_status_valid(const u8 *buf);
bool nvt_frame_valid(const u8 *buf);
bool nvt_pen_frame(const u8 *buf, unsigned int len);
bool nvt_process_pen_frame(struct nvt_data *ts, unsigned int len);
void nvt_release_pen(struct nvt_data *ts);
void nvt_pen_hid_pressure(struct nvt_data *ts, unsigned int pressure);
void nvt_pen_hid_tap(struct nvt_data *ts);
void nvt_dump_frame(const struct nvt_data *ts);
void nvt_reset_touch_baseline(struct nvt_data *ts);
void nvt_process_frame(struct nvt_data *ts);
void nvt_release_contacts(struct nvt_data *ts);

int nvt_pen_link_attach(void);
void nvt_pen_link_detach(void);
void nvt_pen_link_freq(unsigned int freq);
void nvt_pen_link_pressure(unsigned int pressure);
void nvt_pen_link_tap(void);

#endif /* _NOVATEK_N9Z_H */
