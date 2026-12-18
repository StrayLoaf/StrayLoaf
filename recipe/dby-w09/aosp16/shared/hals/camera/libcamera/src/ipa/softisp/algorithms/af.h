/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Contrast autofocus
 */

#pragma once

#include <optional>
#include <stdint.h>
#include <vector>

#include <libcamera/geometry.h>

#include "algorithm.h"

namespace libcamera {

namespace ipa::softisp::algorithms {

class Af : public Algorithm
{
public:
	Af() = default;
	~Af() = default;

	int init(IPAContext &context, const ValueNode &tuningData) override;
	int configure(IPAContext &context, const IPAConfigInfo &configInfo) override;
	void queueRequest(IPAContext &context, const uint32_t frame,
			  IPAFrameContext &frameContext, const ControlList &controls) override;
	void process(IPAContext &context, const uint32_t frame,
		     IPAFrameContext &frameContext,
		     const SwIspStats *stats,
		     ControlList &metadata) override;

private:
	enum class Mode {
		Manual = 0,
		Auto = 1,
		Continuous = 2,
	};

	enum class State {
		Idle = 0,
		Scanning = 1,
		Focused = 2,
		Failed = 3,
	};

	enum class PauseState {
		Running = 0,
		Pausing = 1,
		Paused = 2,
	};

	enum class ScanPhase {
		Coarse,
		Fine,
	};

	enum class CoarseState {
		Initial,
		TestPositive,
		TestNegative,
		Climb,
	};

	struct FocusWindow {
		Rectangle rect;
	};

	int32_t dioptresToHw(float position) const;
	float hwToDioptres(int32_t position) const;
	void requestLens(IPAContext &context, int32_t position);
	void updateLensMotion(IPAContext &context);
	void setMode(IPAContext &context, Mode mode);
	void startScan(IPAContext &context);
	void scheduleProbe(IPAContext &context, int32_t position);
	void advanceScan(IPAContext &context, uint32_t score);
	void startFineScan(IPAContext &context);
	void finishScan(IPAContext &context);
	void cancelScan(IPAContext &context);
	void setWindows(const std::span<const Rectangle> &windows);
	bool windowsChanged(const std::span<const Rectangle> &windows) const;
	uint32_t focusScore(const SwIspStats &stats) const;

	Mode mode_ = Mode::Manual;
	State state_ = State::Idle;
	PauseState pauseState_ = PauseState::Running;
	bool lensPresent_ = false;

	bool useWindows_ = false;
	std::vector<FocusWindow> windows_;

	int32_t lensMin_ = 0;
	int32_t lensMax_ = 1023;
	float lensMaxDioptres_ = 10.0f;
	Rectangle activeArea_;
	Rectangle focusCrop_;

	ScanPhase scanPhase_ = ScanPhase::Coarse;
	CoarseState coarseState_ = CoarseState::Initial;
	int32_t scanMin_ = 0;
	int32_t scanMax_ = 768;
	int32_t scanStep_ = 96;
	int32_t scanStartPos_ = 0;
	int32_t scanDirection_ = 0;
	int32_t lastFocusedPos_ = 0;
	std::vector<int32_t> scanPositions_;
	unsigned int scanIndex_ = 0;
	int32_t scanBestPos_ = 0;
	uint32_t scanBestScore_ = 0;
	int32_t focusedPos_ = 0;
	uint32_t focusedScore_ = 0;
	unsigned int lowScoreCount_ = 0;
	unsigned int focusedStatsCount_ = 0;
	int32_t targetPos_ = 0;
	int32_t scanTarget_ = 0;
	unsigned int settleFrames_ = 0;
	bool waitingForTarget_ = false;
	bool returningToFocus_ = false;
	State finalState_ = State::Idle;
	uint32_t lastFocusValue_ = 0;
};

} /* namespace ipa::softisp::algorithms */

} /* namespace libcamera */
