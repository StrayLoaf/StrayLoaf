// SPDX-License-Identifier: GPL-2.0

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "novatek-n9z.h"

static unsigned int threshold = 0x400;
module_param(threshold, uint, 0644);
MODULE_PARM_DESC(threshold, "触点判定阈值，节点相对基线的偏移量");

static unsigned int pen_amp_enter = NVT_PEN_AMP_ENTER;
module_param(pen_amp_enter, uint, 0644);
MODULE_PARM_DESC(pen_amp_enter, "笔悬浮进入门限，高出动态噪声底的节点差值");

static unsigned int pen_amp_hold = NVT_PEN_AMP_HOLD;
module_param(pen_amp_hold, uint, 0644);
MODULE_PARM_DESC(pen_amp_hold, "已悬浮时的保持门限");

static unsigned int palm_area = 16;
module_param(palm_area, uint, 0644);
MODULE_PARM_DESC(palm_area, "单个区域达到该节点数即判为手掌，0 关闭");

static unsigned int palm_edge_area = 20;
module_param(palm_edge_area, uint, 0644);
MODULE_PARM_DESC(palm_edge_area, "位于边缘附近时判为手掌的节点数，0 关闭");

static unsigned int palm_edge_margin = 4;
module_param(palm_edge_margin, uint, 0644);
MODULE_PARM_DESC(palm_edge_margin, "边缘判定的行列节点距离");

static unsigned int palm_max_contacts = 5;
module_param(palm_max_contacts, uint, 0644);
MODULE_PARM_DESC(palm_max_contacts, "同时触点超过该数量时整帧丢弃，0 关闭");

static unsigned int pos_alpha = 128;
module_param(pos_alpha, uint, 0644);
MODULE_PARM_DESC(pos_alpha, "慢速段的位置平滑权重，256 关闭");

static unsigned int size_alpha = 64;
module_param(size_alpha, uint, 0644);
MODULE_PARM_DESC(size_alpha, "接触尺寸的平滑权重，256 关闭");

static unsigned int freeze_dist = 8;
module_param(freeze_dist, uint, 0644);
MODULE_PARM_DESC(freeze_dist, "单帧位移低于该值时位置不再更新，上报单位，1 单位 1/8 px");

static unsigned int still_dist = 48;
module_param(still_dist, uint, 0644);
MODULE_PARM_DESC(still_dist, "单帧位移超过该值时位置透传，上报单位");

static unsigned int size_gain = 4096;
module_param(size_gain, uint, 0644);
MODULE_PARM_DESC(size_gain, "接触尺寸增益，Q11 定点：2048 为 2σ，4096 为 4σ");

static unsigned int edge_ghost_area = 6;
module_param(edge_ghost_area, uint, 0644);
MODULE_PARM_DESC(edge_ghost_area, "第 0 列鬼影触点的最大节点数，0 关闭");

static unsigned int touch_baseline = 1;
module_param(touch_baseline, uint, 0644);
MODULE_PARM_DESC(touch_baseline, "逐节点建立电容基线，0 使用固定 0x8000");

static unsigned int baseline_frames = 16;
module_param(baseline_frames, uint, 0644);
MODULE_PARM_DESC(baseline_frames, "动态基线预热帧数");

static unsigned int threshold_low = 220;
module_param(threshold_low, uint, 0644);
MODULE_PARM_DESC(threshold_low, "峰值窗口质心参与加权的低门限");

static unsigned int centroid_radius = 2;
module_param(centroid_radius, uint, 0644);
MODULE_PARM_DESC(centroid_radius, "峰值窗口半径，单位节点，最大 4");

static unsigned int touch_edge_strength = 256;
module_param(touch_edge_strength, uint, 0644);
MODULE_PARM_DESC(touch_edge_strength, "触控边缘截断修正强度，0..256");

static unsigned int pen_edge_strength = 256;
module_param(pen_edge_strength, uint, 0644);
MODULE_PARM_DESC(pen_edge_strength, "手写笔边缘截断修正强度，0..256");

#define NVT_EDGE_TABLE_STEP_BITS	5
#define NVT_EDGE_TABLE_ENTRIES		49
#define NVT_EDGE_TABLE_SHIFT		(8 - NVT_EDGE_TABLE_STEP_BITS)

static const u16 nvt_touch_edge_tab[NVT_EDGE_TABLE_ENTRIES] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 28, 44,
	60, 75, 90, 104, 119, 133, 147, 161, 172, 183, 193, 204, 214, 224,
	234, 244, 253, 263, 273, 282, 292, 301, 310, 320, 329, 338, 347,
	357, 366, 375, 384,
};

static const u16 nvt_pen_edge_tab[NVT_EDGE_TABLE_ENTRIES] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 11, 29, 46,
	62, 78, 93, 108, 123, 128, 137, 149, 161, 173, 184, 195, 206, 217,
	228, 238, 248, 259, 269, 279, 289, 298, 308, 318, 327, 337, 346,
	356, 365, 375, 384,
};

static s64 nvt_edge_unfold(s64 v, unsigned int lines, unsigned int frac_bits,
			   const u16 *tab, unsigned int strength)
{
	s64 max, margin, side, m_q8, mu_q8, delta_q8;
	unsigned int idx, frac, shift;
	bool high_side;

	if (!strength || lines < 2 || frac_bits < 8)
		return v;
	if (strength > 256)
		strength = 256;

	max = (s64)(lines - 1) << frac_bits;
	if (v < 0)
		v = 0;
	if (v > max)
		v = max;
	margin = (s64)(NVT_EDGE_TABLE_ENTRIES - 1) <<
		 (frac_bits - NVT_EDGE_TABLE_STEP_BITS);
	if (v >= margin && v <= max - margin)
		return v;

	high_side = v > max - margin;
	side = high_side ? max - v : v;
	shift = frac_bits - 8;
	m_q8 = side;
	if (shift)
		m_q8 = (side + ((s64)1 << (shift - 1))) >> shift;
	idx = m_q8 >> NVT_EDGE_TABLE_SHIFT;
	if (idx >= NVT_EDGE_TABLE_ENTRIES - 1) {
		mu_q8 = m_q8;
	} else {
		frac = m_q8 & ((1 << NVT_EDGE_TABLE_SHIFT) - 1);
		mu_q8 = tab[idx] +
			div_s64((s64)((s32)tab[idx + 1] - (s32)tab[idx]) *
				frac, 1 << NVT_EDGE_TABLE_SHIFT);
	}
	delta_q8 = div_s64((mu_q8 - m_q8) * (s64)strength, 256);
	side += delta_q8 << shift;
	if (side < 0)
		side = 0;
	if (side > max)
		side = max;
	return high_side ? max - side : side;
}

bool nvt_status_valid(const u8 *buf)
{
	if (buf[0] != 0xff || buf[1] != 0xff || !(buf[2] & 0x40))
		return false;

	/* bit6 标记有效帧，求和校验排除该位 */
	return (u8)((buf[2] & 0xBF) + buf[3] + buf[4] + buf[5]) == 0;
}

bool nvt_frame_valid(const u8 *buf)
{
	unsigned int i, near = 0;

	if (!nvt_status_valid(buf))
		return false;

	for (i = 0; i < NVT_FRAME_NODES; i++) {
		s16 delta = (s16)(get_unaligned_le16(buf +
						     NVT_FRAME_NODE_OFFSET +
						     i * 2) -
				  NVT_NODE_BASELINE);

		if (delta >= -NVT_AFE_WINDOW && delta <= NVT_AFE_WINDOW)
			near++;
	}

	return near * 100 >= NVT_FRAME_NODES * NVT_AFE_VALID_PCT;
}

bool nvt_pen_frame(const u8 *buf, unsigned int len)
{
	if (len < NVT_FRAME_NODE_OFFSET + NVT_PEN_SYNC_LEN)
		return false;

	if (!nvt_status_valid(buf))
		return false;

	return buf[NVT_FRAME_NODE_OFFSET] == NVT_PEN_SYNC0 &&
	       buf[NVT_FRAME_NODE_OFFSET + 1] == NVT_PEN_SYNC1 &&
	       buf[NVT_FRAME_NODE_OFFSET + 2] == NVT_PEN_SYNC1 &&
	       buf[NVT_FRAME_NODE_OFFSET + 3] == NVT_PEN_SYNC0;
}

static u16 nvt_pen_node(const u8 *buf, unsigned int node)
{
	return get_unaligned_le16(buf + NVT_PEN_NODE_OFFSET + node * 2);
}

static u16 nvt_pen_floor(const u16 *vals, unsigned int count,
			 unsigned int peak, unsigned int start,
			 unsigned int step)
{
	unsigned int i, sum = 0;

	for (i = 0; i < 4; i++)
		sum += vals[(peak + start + i * step) % count];

	return sum / 4 + NVT_PEN_FLOOR_MARGIN;
}

static s64 nvt_pen_centroid_q16(const u16 *vals, unsigned int count,
				unsigned int peak, u16 floor)
{
	unsigned int lo = peak > 2 ? peak - 2 : 0;
	unsigned int hi = min(peak + 2, count - 1);
	s64 sum_w = 0, sum_pos = 0;
	unsigned int i;

	for (i = lo; i <= hi; i++) {
		int w = vals[i] > floor ? (int)vals[i] - (int)floor : 0;

		if (w <= 0)
			continue;
		sum_w += w;
		sum_pos += (s64)i * w;
	}

	if (!sum_w)
		return (s64)peak << 14;

	return div_s64(sum_pos << 14, sum_w);
}

static bool nvt_pen_x_track(const u8 *buf, s64 *q16, unsigned int *amp)
{
	u16 rows[NVT_PEN_X_ZONES][NVT_PEN_X_LINES];
	u16 profile[NVT_PEN_X_LINES] = { 0 };
	u16 floors[NVT_PEN_X_ZONES];
	unsigned int scores[NVT_PEN_X_ZONES];
	bool use[NVT_PEN_X_ZONES] = { 0 };
	unsigned int zone, col, peak_col = 0;
	unsigned int best_val = 0, best_col = 0;
	unsigned int strong_zone = 0, strong_score = 0;

	for (zone = 0; zone < NVT_PEN_X_ZONES; zone++) {
		for (col = 0; col < NVT_PEN_X_LINES; col++) {
			u16 v = nvt_pen_node(buf, NVT_PEN_X_BASE +
					     zone * NVT_PEN_X_LINES + col);

			rows[zone][col] = v;
			if (v > best_val) {
				best_val = v;
				best_col = col;
			}
		}
	}

	for (zone = 0; zone < NVT_PEN_X_ZONES; zone++) {
		floors[zone] = nvt_pen_floor(rows[zone], NVT_PEN_X_LINES,
					     best_col, 10, 4);
		scores[zone] = rows[zone][best_col] > floors[zone] ?
			       rows[zone][best_col] - floors[zone] : 0;
		if (scores[zone] > strong_score) {
			strong_score = scores[zone];
			strong_zone = zone;
		}
	}
	if (!strong_score) {
		*amp = 0;
		*q16 = 0;
		return false;
	}

	use[strong_zone] = true;
	if (strong_zone > 0 &&
	    scores[strong_zone - 1] * 4 >= strong_score)
		use[strong_zone - 1] = true;
	if (strong_zone + 1 < NVT_PEN_X_ZONES &&
	    scores[strong_zone + 1] * 4 >= strong_score)
		use[strong_zone + 1] = true;

	for (zone = 0; zone < NVT_PEN_X_ZONES; zone++) {
		if (!use[zone])
			continue;
		for (col = 0; col < NVT_PEN_X_LINES; col++) {
			u16 v = rows[zone][col];
			u32 sum;

			if (v <= floors[zone])
				continue;
			sum = profile[col] + v - floors[zone];
			profile[col] = (u16)min(sum, 0xffffu);
		}
	}
	for (col = 1; col < NVT_PEN_X_LINES; col++)
		if (profile[col] > profile[peak_col])
			peak_col = col;
	if (!profile[peak_col]) {
		*amp = 0;
		*q16 = 0;
		return false;
	}

	*amp = strong_score;
	*q16 = nvt_pen_centroid_q16(profile, NVT_PEN_X_LINES, peak_col, 0);
	return true;
}

static bool nvt_pen_y_track(const u8 *buf, unsigned int base,
			    s64 *q16, unsigned int *amp)
{
	u16 vals[NVT_PEN_Y_SLOTS], best_vals[NVT_PEN_Y_SLOTS];
	unsigned int phase, i;
	unsigned int best_slot = 0, best_score = 0;
	u16 best_floor = 0;
	bool found = false;

	for (phase = 0; phase < NVT_PEN_Y_PHASES; phase++) {
		unsigned int slot = 0;
		u16 floor, score;

		for (i = 0; i < NVT_PEN_Y_SLOTS; i++)
			vals[i] = nvt_pen_node(buf, base + phase +
					       i * NVT_PEN_Y_STRIDE);
		for (i = 1; i < NVT_PEN_Y_SLOTS; i++)
			if (vals[i] > vals[slot])
				slot = i;

		floor = nvt_pen_floor(vals, NVT_PEN_Y_SLOTS, slot, 15, 5);
		score = vals[slot] > floor ? vals[slot] - floor : 0;
		if (score > best_score) {
			best_score = score;
			best_slot = slot;
			best_floor = floor;
			memcpy(best_vals, vals, sizeof(best_vals));
			found = true;
		}
	}

	if (!found) {
		*amp = 0;
		*q16 = 0;
		return false;
	}

	*amp = best_score;
	*q16 = nvt_pen_centroid_q16(best_vals, NVT_PEN_Y_SLOTS,
				    best_slot, best_floor);
	return true;
}

void nvt_logical_size(const struct nvt_data *ts, u32 *width, u32 *height)
{
	switch (ts->orientation) {
	case DRM_MODE_PANEL_ORIENTATION_RIGHT_UP:
	case DRM_MODE_PANEL_ORIENTATION_LEFT_UP:
		*width = ts->y_max;
		*height = ts->x_max;
		break;
	default:
		*width = ts->x_max;
		*height = ts->y_max;
		break;
	}
}

static void nvt_rotate(const struct nvt_data *ts, int *x, int *y)
{
	int nx = *x;
	int ny = *y;
	u32 x_span = ts->x_max * NVT_COORD_SCALE;
	u32 y_span = ts->y_max * NVT_COORD_SCALE;

	switch (ts->orientation) {
	case DRM_MODE_PANEL_ORIENTATION_RIGHT_UP:
		*x = ny;
		*y = x_span - 1 - nx;
		break;
	case DRM_MODE_PANEL_ORIENTATION_LEFT_UP:
		*x = y_span - 1 - ny;
		*y = nx;
		break;
	case DRM_MODE_PANEL_ORIENTATION_BOTTOM_UP:
		*x = x_span - 1 - nx;
		*y = y_span - 1 - ny;
		break;
	default:
		break;
	}
}

static int nvt_pen_px(s64 q16, unsigned int lines, u32 max)
{
	s64 span = (s64)max * NVT_COORD_SCALE;
	s64 px = div_s64(q16 * span + (s64)8192 * span, 16384LL * lines);

	return clamp_val(px, 0, span - 1);
}

bool nvt_process_pen_frame(struct nvt_data *ts, unsigned int len)
{
	const u8 *buf = ts->rx_buf;
	unsigned int amp0 = 0, amp1 = 0, amp_x = 0, amp_y;
	unsigned int th;
	s64 xq, yq0 = 0, yq1 = 0, yq;
	bool ok0, ok1, x_ok;
	int x, y;

	if (len < NVT_PEN_FRAME_LEN || !ts->pen_input)
		return false;

	x_ok = nvt_pen_x_track(buf, &xq, &amp_x);
	ok0 = nvt_pen_y_track(buf, NVT_PEN_Y_BASE0, &yq0, &amp0);
	ok1 = nvt_pen_y_track(buf, NVT_PEN_Y_BASE1, &yq1, &amp1);

	if (ok1 && (!ok0 || amp1 > amp0 * 2)) {
		yq = yq1;
		amp_y = amp1;
	} else {
		yq = yq0;
		amp_y = amp0;
	}

	th = ts->pen_in_range ? READ_ONCE(pen_amp_hold) :
				READ_ONCE(pen_amp_enter);
	if (!x_ok || !(ok0 || ok1) || amp_x < th || amp_y < th) {
		if (!ts->pen_in_range)
			return true;
		ts->pen_lost_frames++;
		if (ts->pen_lost_frames >= (ts->pen_pressure ?
					    NVT_PEN_LOST_FRAMES :
					    NVT_PEN_HOVER_LOST_FRAMES)) {
			nvt_release_pen(ts);
			ts->pen_in_range = false;
			ts->pen_lost_frames = 0;
		}
		return true;
	}

	ts->pen_in_range = true;
	ts->pen_lost_frames = 0;

	xq = nvt_edge_unfold(xq, NVT_PEN_X_LINES, 14, nvt_pen_edge_tab,
			     READ_ONCE(pen_edge_strength));
	yq = nvt_edge_unfold(yq, NVT_PEN_Y_SLOTS, 14, nvt_pen_edge_tab,
			     READ_ONCE(pen_edge_strength));

	x = nvt_pen_px(xq, NVT_PEN_X_LINES, ts->x_max);
	y = nvt_pen_px(yq, NVT_PEN_Y_SLOTS, ts->y_max);
	nvt_rotate(ts, &x, &y);

	if (ts->pen_active &&
	    (abs(x - ts->pen_x) > NVT_PEN_JUMP_LIMIT ||
	     abs(y - ts->pen_y) > NVT_PEN_JUMP_LIMIT)) {
		ts->pen_lost_frames++;
		if (ts->pen_lost_frames >= NVT_PEN_LOST_FRAMES) {
			nvt_release_pen(ts);
			ts->pen_in_range = false;
			ts->pen_lost_frames = 0;
		}
		return true;
	}

	if (!ts->pen_active || !ts->pen_filter_valid) {
		ts->pen_filt_x_q8 = (s32)x << 8;
		ts->pen_filt_y_q8 = (s32)y << 8;
		ts->pen_speed_q8 = 0;
		ts->pen_filter_valid = true;
	} else {
		s32 tx = (s32)x << 8;
		s32 ty = (s32)y << 8;
		s32 dx = abs(tx - ts->pen_filt_x_q8);
		s32 dy = abs(ty - ts->pen_filt_y_q8);
		s32 spd, alpha;

		ts->pen_speed_q8 += ((dx + dy - ts->pen_speed_q8) * 128) >> 8;
		spd = ts->pen_speed_q8 >> 8;
		if (spd <= 8)
			alpha = 160;
		else if (spd < 36)
			alpha = 160 + ((spd - 8) * 96) / 28;
		else
			alpha = 256;
		ts->pen_filt_x_q8 += ((tx - ts->pen_filt_x_q8) * alpha) >> 8;
		ts->pen_filt_y_q8 += ((ty - ts->pen_filt_y_q8) * alpha) >> 8;
	}
	x = (ts->pen_filt_x_q8 + 128) >> 8;
	y = (ts->pen_filt_y_q8 + 128) >> 8;

	if (!ts->pen_active || x != ts->pen_x || y != ts->pen_y) {
		input_report_key(ts->pen_input, BTN_TOOL_PEN, 1);
		input_report_abs(ts->pen_input, ABS_X, x);
		input_report_abs(ts->pen_input, ABS_Y, y);

		if (ts->pen_pressure)
			input_report_abs(ts->pen_input, ABS_PRESSURE,
					 ts->pen_pressure);
		if (ts->pen_eraser)
			input_report_key(ts->pen_input, BTN_TOOL_RUBBER, 1);
		input_report_key(ts->pen_input, BTN_TOUCH,
				 ts->pen_pressure > 0);
		input_sync(ts->pen_input);
		ts->pen_x = x;
		ts->pen_y = y;
		ts->pen_active = true;
	}

	ts->pen_last = jiffies;
	return true;
}

void nvt_release_pen(struct nvt_data *ts)
{
	ts->pen_in_range = false;
	ts->pen_filter_valid = false;
	ts->pen_lost_frames = 0;
	ts->pen_tip_down = false;

	if (!ts->pen_input)
		return;
	if (!ts->pen_active && !ts->pen_pressure)
		return;

	input_report_abs(ts->pen_input, ABS_PRESSURE, 0);
	input_report_key(ts->pen_input, BTN_TOUCH, 0);
	input_report_key(ts->pen_input, BTN_TOOL_PEN, 0);
	input_report_key(ts->pen_input, BTN_TOOL_RUBBER, 0);
	input_sync(ts->pen_input);
	ts->pen_active = false;
	ts->pen_pressure = 0;
}

void nvt_pen_hid_pressure(struct nvt_data *ts, unsigned int pressure)
{
	if (!ts->pen_input || !ts->pen_active)
		return;

	if (pressure >= NVT_PEN_TIP_DOWN_MIN) {
		ts->pen_tip_down = true;
	} else if (pressure < NVT_PEN_TIP_UP_MAX) {
		ts->pen_tip_down = false;
	} else if (!ts->pen_tip_down) {
		pressure = 0;
	}

	if (!ts->pen_tip_down)
		pressure = 0;
	pressure = min(pressure, NVT_PEN_RAW_PRESSURE_MAX);
	pressure = pressure * NVT_PEN_PRESSURE_MAX / NVT_PEN_RAW_PRESSURE_MAX;
	if (pressure == ts->pen_pressure)
		return;

	input_report_abs(ts->pen_input, ABS_PRESSURE, pressure);
	input_report_key(ts->pen_input, BTN_TOUCH, ts->pen_tip_down);
	input_sync(ts->pen_input);
	ts->pen_pressure = pressure;
}

void nvt_pen_hid_tap(struct nvt_data *ts)
{
	if (!ts->pen_input)
		return;

	ts->pen_eraser = !ts->pen_eraser;
	if (!ts->pen_active)
		return;
	input_report_key(ts->pen_input, BTN_TOOL_RUBBER, ts->pen_eraser);
	input_sync(ts->pen_input);
}

void nvt_dump_frame(const struct nvt_data *ts)
{
	const u8 *buf = ts->rx_buf;
	unsigned int near = 0, below = 0, above = 0;
	s64 sum = 0;
	int min = INT_MAX, max = INT_MIN;
	unsigned int i;

	for (i = 0; i < NVT_FRAME_NODES; i++) {
		s16 d = (s16)(get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET +
						 i * 2) - NVT_NODE_BASELINE);

		sum += d;
		if (d < min)
			min = d;
		if (d > max)
			max = d;
		if (d < -NVT_AFE_WINDOW)
			below++;
		else if (d > NVT_AFE_WINDOW)
			above++;
		else
			near++;
	}

	dev_info(&ts->spi->dev,
		 "frame %02x%02x%02x%02x%02x%02x near=%u below=%u above=%u min=%d max=%d mean=%lld\n",
		 buf[0], buf[1], buf[2], buf[3], buf[4], buf[5],
		 near, below, above, min, max, div_s64(sum, NVT_FRAME_NODES));

	dev_info(&ts->spi->dev, "nodes %04x %04x %04x %04x %04x %04x %04x %04x\n",
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 2),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 4),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 6),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 8),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 10),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 12),
		 get_unaligned_le16(buf + NVT_FRAME_NODE_OFFSET + 14));
}

static bool nvt_edge_ghost(const struct nvt_data *ts, int row_node)
{
	int row, col;

	for (row = max(row_node - 2, 0);
	     row <= min(row_node + 2, NVT_ROWS - 1); row++) {
		for (col = NVT_COLS - 4; col < NVT_COLS; col++) {
			int idx = row * NVT_COLS + col;

			if (idx >= NVT_FRAME_NODES)
				continue;
			if (ts->delta[idx] > (int)threshold)
				return true;
		}
	}

	return false;
}

void nvt_reset_touch_baseline(struct nvt_data *ts)
{
	ts->baseline_ready = false;
	ts->baseline_frames = 0;
	memset(ts->baseline_acc, 0, sizeof(ts->baseline_acc));
}

static bool nvt_touch_prepare(struct nvt_data *ts, const u8 *p)
{
	unsigned int frames = max_t(unsigned int, READ_ONCE(baseline_frames), 1u);
	unsigned int i;

	if (!READ_ONCE(touch_baseline)) {
		for (i = 0; i < NVT_FRAME_NODES; i++) {
			s32 d = (s32)get_unaligned_le16(p + i * 2) -
				NVT_NODE_BASELINE;

			ts->delta[i] = clamp_val(d, -32768, 32767);
		}
		goto out;
	}

	if (!ts->baseline_ready) {
		bool quiet = true;

		for (i = 0; i < NVT_FRAME_NODES; i++) {
			s32 raw = get_unaligned_le16(p + i * 2);

			if (abs(raw - (s32)NVT_NODE_BASELINE) >
			    (s32)threshold) {
				quiet = false;
				break;
			}
		}
		if (!quiet) {
			ts->baseline_frames = 0;
			memset(ts->baseline_acc, 0, sizeof(ts->baseline_acc));
			return false;
		}

		for (i = 0; i < NVT_FRAME_NODES; i++)
			ts->baseline_acc[i] += get_unaligned_le16(p + i * 2);
		ts->baseline_frames++;
		if (ts->baseline_frames >= frames) {
			for (i = 0; i < NVT_FRAME_NODES; i++)
				ts->baseline[i] = DIV_ROUND_CLOSEST(ts->baseline_acc[i],
								   frames);
			ts->baseline_ready = true;
		}
		return false;
	}

	/* 触点邻域暂停参考值跟踪，防止持续按压改变参考值 */
	bitmap_zero(ts->baseline_hold, NVT_FRAME_NODES);
	for (i = 0; i < NVT_FRAME_NODES; i++) {
		s32 raw = get_unaligned_le16(p + i * 2);
		int row, col;

		if (raw - (s32)ts->baseline[i] <= (s32)threshold)
			continue;
		row = i / NVT_COLS;
		col = i % NVT_COLS;
		for (int dr = -1; dr <= 1; dr++) {
			for (int dc = -1; dc <= 1; dc++) {
				int nr = row + dr;
				int nc = col + dc;
				int nidx;

				if (nr < 0 || nr >= NVT_ROWS ||
				    nc < 0 || nc >= NVT_COLS)
					continue;
				nidx = nr * NVT_COLS + nc;
				if (nidx < NVT_FRAME_NODES)
					set_bit(nidx, ts->baseline_hold);
			}
		}
	}

	for (i = 0; i < NVT_FRAME_NODES; i++) {
		s32 raw = get_unaligned_le16(p + i * 2);
		s32 d = raw - (s32)ts->baseline[i];

		ts->delta[i] = clamp_val(d, -32768, 32767);
		if (test_bit(i, ts->baseline_hold))
			continue;
		if (raw > (s32)ts->baseline[i])
			ts->baseline[i]++;
		else if (raw < (s32)ts->baseline[i])
			ts->baseline[i]--;
	}

out:
	ts->delta[NVT_FRAME_NODES] = 0;
	ts->delta[NVT_FRAME_NODES + 1] = 0;
	return true;
}

static int nvt_peak_window_centroid(const struct nvt_data *ts, int peak_idx,
				    int *row_q8, int *col_q8)
{
	unsigned int low = READ_ONCE(threshold_low);
	int radius = READ_ONCE(centroid_radius);
	int peak_row = peak_idx / NVT_COLS;
	int peak_col = peak_idx % NVT_COLS;
	int r0, r1, c0, c1, support = 0;
	s64 sum_w = 0, sum_x = 0, sum_y = 0;

	if ((unsigned int)ts->delta[peak_idx] <= low)
		return 0;
	if (radius < 0)
		radius = 0;
	if (radius > 4)
		radius = 4;
	r0 = max(peak_row - radius, 0);
	r1 = min(peak_row + radius, NVT_ROWS - 1);
	c0 = max(peak_col - radius, 0);
	c1 = min(peak_col + radius, NVT_COLS - 1);

	for (int r = r0; r <= r1; r++) {
		for (int c = c0; c <= c1; c++) {
			int idx = r * NVT_COLS + c;
			int d, w;

			if (idx >= NVT_FRAME_NODES)
				continue;
			d = ts->delta[idx];
			if (d <= (int)low)
				continue;
			w = d - (int)low;
			support++;
			sum_w += w;
			sum_x += (s64)c * w * NVT_CENTROID_ONE;
			sum_y += (s64)r * w * NVT_CENTROID_ONE;
		}
	}
	if (!sum_w)
		return 0;

	*row_q8 = DIV_ROUND_CLOSEST(sum_y, sum_w);
	*col_q8 = DIV_ROUND_CLOSEST(sum_x, sum_w);
	return support;
}

static int nvt_atan2_mrad(s64 y, s64 x)
{
	static const int atan_tab[9] = {
		0, 124, 245, 359, 464, 559, 644, 719, 785,
	};
	u64 ax = x < 0 ? -x : x;
	u64 ay = y < 0 ? -y : y;
	u64 max, min, pos;
	int idx, frac, angle;

	if (ax == 0 && ay == 0)
		return 0;
	max = ax > ay ? ax : ay;
	min = ax > ay ? ay : ax;
	pos = min * 8000 / max;
	idx = pos / 1000;
	frac = pos % 1000;
	if (idx >= 8)
		angle = atan_tab[8];
	else
		angle = atan_tab[idx] +
			(int)((atan_tab[idx + 1] - atan_tab[idx]) *
			      (s64)frac / 1000);
	if (ax < ay)
		angle = 1571 - angle;
	if (x < 0)
		angle = 3141 - angle;
	if (y < 0)
		angle = -angle;

	return angle;
}

static void nvt_contact_size(const struct nvt_data *ts, s64 sum_w,
			     s64 sum_xx, s64 sum_yy, s64 sum_xy,
			     int row_c, int col_c, int *major, int *minor,
			     int *orientation, bool *eccentric)
{
	s64 step_x = div64_s64((s64)ts->y_max * 256, NVT_ROWS);
	s64 step_y = div64_s64((s64)ts->x_max * 256, NVT_COLS);
	s64 ex2, ey2, exy, mx, my, vx, vy, cov;
	s64 vsum, vdiff, disc, l1, l2;

	if (sum_w <= 0) {
		*major = 0;
		*minor = 0;
		*orientation = 0;
		*eccentric = false;
		return;
	}

	ex2 = div64_s64(sum_xx * NVT_CENTROID_ONE * NVT_CENTROID_ONE, sum_w);
	ey2 = div64_s64(sum_yy * NVT_CENTROID_ONE * NVT_CENTROID_ONE, sum_w);
	exy = div64_s64(sum_xy * NVT_CENTROID_ONE * NVT_CENTROID_ONE, sum_w);
	mx = col_c;
	my = row_c;
	vx = ex2 - mx * mx;
	vy = ey2 - my * my;
	cov = exy - mx * my;
	if (vx < 0)
		vx = 0;
	if (vy < 0)
		vy = 0;

	vx = (vx * step_x * step_x) >> (2 * NVT_CENTROID_BITS + 8);
	vy = (vy * step_y * step_y) >> (2 * NVT_CENTROID_BITS + 8);
	cov = (cov * step_x * step_y) >> (2 * NVT_CENTROID_BITS + 8);

	vsum = vx + vy;
	vdiff = vx - vy;
	disc = int_sqrt64(vdiff * vdiff + 4 * cov * cov);
	l1 = (vsum + disc) >> 1;
	l2 = (vsum - disc) >> 1;
	if (l2 < 0)
		l2 = 0;

	*major = min_t(u64, (int_sqrt64(l1) * (u64)size_gain) >> 11,
		       NVT_MAJOR_MAX);
	*minor = min_t(u64, (int_sqrt64(l2) * (u64)size_gain) >> 11,
		       NVT_MAJOR_MAX);
	if (*minor * 2 < *major)
		*minor = *major / 2;
	*eccentric = (l1 - l2) * 2 > vsum;
	*orientation = nvt_atan2_mrad(2 * cov, vdiff) / 2;
}

static int nvt_scan_contacts(struct nvt_data *ts, struct nvt_contact *out)
{
	int found = 0;
	int i;

	bitmap_zero(ts->visited, NVT_FRAME_NODES);

	for (i = 0; i < NVT_FRAME_NODES; i++) {
		s64 sum_w = 0, sum_x = 0, sum_y = 0;
		s64 sum_xx = 0, sum_yy = 0, sum_xy = 0;
		int head = 0, tail = 0;
		int peak_idx, peak, area;
		int row_c, col_c, row_s, col_s, row_node, col_node, edge;
		int support, half;

		if (test_bit(i, ts->visited))
			continue;
		if (ts->delta[i] <= (int)threshold)
			continue;

		ts->stack[tail++] = i;
		set_bit(i, ts->visited);
		peak_idx = i;

		while (head < tail) {
			int idx = ts->stack[head++];
			int row = idx / NVT_COLS;
			int col = idx % NVT_COLS;
			int d = ts->delta[idx];

			if (d > ts->delta[peak_idx])
				peak_idx = idx;

			for (int dr = -1; dr <= 1; dr++) {
				for (int dc = -1; dc <= 1; dc++) {
					int nr = row + dr;
					int nc = col + dc;
					int nidx;

					if (nr < 0 || nr >= NVT_ROWS ||
					    nc < 0 || nc >= NVT_COLS)
						continue;
					nidx = nr * NVT_COLS + nc;
					if (nidx >= NVT_FRAME_NODES)
						continue;
					if (test_bit(nidx, ts->visited))
						continue;
					if (ts->delta[nidx] <= (int)threshold)
						continue;
					set_bit(nidx, ts->visited);
					ts->stack[tail++] = nidx;
				}
			}
		}

		if (found >= NVT_MAX_TOUCH)
			continue;

		area = tail;
		peak = ts->delta[peak_idx];
		support = nvt_peak_window_centroid(ts, peak_idx, &row_c, &col_c);
		if (!support)
			continue;
		row_node = row_c >> NVT_CENTROID_BITS;
		col_node = col_c >> NVT_CENTROID_BITS;
		edge = min(min(col_node, NVT_COLS - 1 - col_node),
			   min(row_node, NVT_ROWS - 1 - row_node));

		if (col_node == 0 && area <= (int)edge_ghost_area &&
		    nvt_edge_ghost(ts, row_node))
			continue;

		if (palm_area && area >= (int)palm_area) {
			ts->palm_blob_seen = true;
			continue;
		}

		if (palm_edge_area && area >= (int)palm_edge_area &&
		    edge <= (int)palm_edge_margin)
			continue;

		out[found].row = row_c;
		out[found].col = col_c;
		out[found].area = area;
		out[found].support = support;
		out[found].pressure = min(peak / 16, 255);

		half = peak / 2;
		sum_w = 0;
		sum_x = 0;
		sum_y = 0;
		sum_xx = 0;
		sum_yy = 0;
		sum_xy = 0;
		for (int k = 0; k < tail; k++) {
			int idx = ts->stack[k];
			int sc = idx % NVT_COLS;
			int sr = idx / NVT_COLS;
			int sd = ts->delta[idx];

			if (sd < half || sd <= (int)threshold)
				continue;
			sum_w += sd;
			sum_x += (s64)sc * sd * NVT_CENTROID_ONE;
			sum_y += (s64)sr * sd * NVT_CENTROID_ONE;
			sum_xx += (s64)sc * sc * sd;
			sum_yy += (s64)sr * sr * sd;
			sum_xy += (s64)sc * sr * sd;
		}
		row_s = DIV_ROUND_CLOSEST(sum_y, sum_w);
		col_s = DIV_ROUND_CLOSEST(sum_x, sum_w);

		out[found].major = 0;
		out[found].minor = 0;
		out[found].orientation = 0;
		out[found].eccentric = false;
		nvt_contact_size(ts, sum_w, sum_xx, sum_yy, sum_xy, row_s, col_s,
				 &out[found].major, &out[found].minor,
				 &out[found].orientation, &out[found].eccentric);
		found++;
	}

	return found;
}

static u32 nvt_node_px(u64 v, unsigned int lines, u32 max)
{
	u64 span = (u64)max * NVT_COORD_SCALE;
	u64 out = (v * span + (NVT_CENTROID_ONE / 2) * (u64)span) /
		  ((u64)NVT_CENTROID_ONE * lines);

	if (out >= span)
		out = span - 1;

	return out;
}

static void nvt_map_coords(struct nvt_data *ts, struct nvt_contact *c)
{
	s64 col = nvt_edge_unfold(c->col, NVT_COLS, NVT_CENTROID_BITS,
				  nvt_touch_edge_tab,
				  READ_ONCE(touch_edge_strength));
	s64 row = nvt_edge_unfold(c->row, NVT_ROWS, NVT_CENTROID_BITS,
				  nvt_touch_edge_tab,
				  READ_ONCE(touch_edge_strength));
	int x = nvt_node_px(col, NVT_COLS, ts->x_max);
	int y = nvt_node_px(row, NVT_ROWS, ts->y_max);

	nvt_rotate(ts, &x, &y);

	c->x = x;
	c->y = y;
}

static void nvt_smooth_apply(struct nvt_data *ts, int slot,
			     struct nvt_contact *c)
{
	struct nvt_smooth *s = &ts->smooth[slot];
	s32 nx = (s32)((u32)c->x << 8);
	s32 ny = (s32)((u32)c->y << 8);
	s32 nmajor = (s32)((u32)c->major << 8);
	s32 nminor = (s32)((u32)c->minor << 8);
	s32 dist;
	u32 alpha;
	bool lift;

	if (!s->valid) {
		s->x = nx;
		s->y = ny;
		s->major = nmajor;
		s->minor = nminor;
		s->orientation = c->orientation;
		s->area_ref = c->area;
		s->lift_frames = 0;
		s->valid = true;
		return;
	}

	if (c->area >= (int)s->area_ref) {
		s->area_ref = c->area;
		s->lift_frames = 0;
	}

	dist = max(abs(nx - s->x), abs(ny - s->y)) >> 8;
	if (!still_dist || still_dist <= freeze_dist || dist >= (s32)still_dist) {
		alpha = 256;
	} else if (dist <= (s32)freeze_dist) {
		alpha = 0;
	} else {
		alpha = (u32)pos_alpha * (u32)(dist - (s32)freeze_dist) /
			(u32)(still_dist - freeze_dist);
		if (alpha > 256)
			alpha = 256;
	}

	lift = c->area * 3 < (int)s->area_ref * 2 &&
	       s->lift_frames < NVT_LIFT_HOLD_FRAMES;
	if (lift) {
		s->lift_frames++;
	} else {
		s->x += ((nx - s->x) * (s32)alpha) >> 8;
		s->y += ((ny - s->y) * (s32)alpha) >> 8;
	}
	s->major += ((nmajor - s->major) * (s32)size_alpha) >> 8;
	s->minor += ((nminor - s->minor) * (s32)size_alpha) >> 8;
	if (c->eccentric)
		s->orientation = c->orientation;

	c->x = (s->x + 128) >> 8;
	c->y = (s->y + 128) >> 8;
	c->major = (s->major + 128) >> 8;
	c->minor = (s->minor + 128) >> 8;
	c->orientation = s->orientation;
}

static void nvt_report_contacts(struct nvt_data *ts, struct nvt_contact *cur,
				int count)
{
	bool taken[NVT_MAX_TOUCH] = { };
	int slot_of[NVT_MAX_TOUCH] = { };
	int i, j;

	for (i = 0; i < count; i++) {
		int best = -1, best_dist = INT_MAX;

		slot_of[i] = -1;
		for (j = 0; j < NVT_MAX_TOUCH; j++) {
			int dist;

			if (!ts->prev[j].used || taken[j])
				continue;
			dist = abs(ts->prev[j].row - cur[i].row) +
			       abs(ts->prev[j].col - cur[i].col);
			if (dist < best_dist) {
				best_dist = dist;
				best = j;
			}
		}

		if (best >= 0 && best_dist <= NVT_TRACK_DIST * NVT_CENTROID_ONE) {
			slot_of[i] = best;
			taken[best] = true;
			cur[i].id = ts->prev[best].id;
		}
	}

	for (j = 0; j < NVT_MAX_TOUCH; j++) {
		if (ts->prev[j].used && !taken[j]) {
			input_mt_slot(ts->input, j);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
			ts->prev[j].used = false;
			ts->smooth[j].valid = false;
		}
	}

	for (i = 0; i < count; i++) {
		if (slot_of[i] >= 0)
			continue;
		if (cur[i].support < NVT_LAND_AREA)
			continue;
		for (j = 0; j < NVT_MAX_TOUCH; j++) {
			if (ts->prev[j].used || taken[j])
				continue;
			slot_of[i] = j;
			taken[j] = true;
			cur[i].id = ++ts->next_id;
			break;
		}
	}

	for (i = 0; i < count; i++) {
		j = slot_of[i];
		if (j < 0)
			continue;

		nvt_smooth_apply(ts, j, &cur[i]);

		input_mt_slot(ts->input, j);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		input_report_abs(ts->input, ABS_MT_POSITION_X, cur[i].x);
		input_report_abs(ts->input, ABS_MT_POSITION_Y, cur[i].y);
		input_report_abs(ts->input, ABS_MT_PRESSURE, cur[i].pressure);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, cur[i].major);
		input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, cur[i].minor);
		input_report_abs(ts->input, ABS_MT_ORIENTATION, cur[i].orientation);

		ts->prev[j] = cur[i];
		ts->prev[j].used = true;
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

void nvt_process_frame(struct nvt_data *ts)
{
	struct nvt_contact contacts[NVT_MAX_TOUCH] = { };
	const u8 *p = ts->rx_buf + NVT_FRAME_NODE_OFFSET;
	int count, i;

	if (!nvt_touch_prepare(ts, p))
		return;

	ts->palm_blob_seen = false;
	count = nvt_scan_contacts(ts, contacts);

	if (ts->palm_blob_seen) {
		ts->palm_lock_until = jiffies +
				      msecs_to_jiffies(NVT_PALM_LOCK_MS);
		count = 0;
	} else if (time_before(jiffies, ts->palm_lock_until)) {
		count = 0;
	}

	if (palm_max_contacts && count > (int)palm_max_contacts) {
		dev_dbg_ratelimited(&ts->spi->dev,
				    "palm rejected: %d contacts\n", count);
		ts->palm_lock_until = jiffies +
				      msecs_to_jiffies(NVT_PALM_LOCK_MS);
		count = 0;
	}

	if (!count && !ts->touch_active)
		return;
	ts->touch_active = count > 0;

	for (i = 0; i < count; i++)
		nvt_map_coords(ts, &contacts[i]);

	nvt_report_contacts(ts, contacts, count);
}

void nvt_release_contacts(struct nvt_data *ts)
{
	bool active = false;
	int i;

	for (i = 0; i < NVT_MAX_TOUCH; i++) {
		if (!ts->prev[i].used)
			continue;
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		ts->prev[i].used = false;
		ts->smooth[i].valid = false;
		active = true;
	}

	if (!active)
		return;

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	ts->touch_active = false;
}
