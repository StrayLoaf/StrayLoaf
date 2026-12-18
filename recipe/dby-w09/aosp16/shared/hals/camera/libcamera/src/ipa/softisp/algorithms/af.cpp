/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Contrast autofocus
 */

#include "af.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>

#include <linux/v4l2-controls.h>

#include <libcamera/base/log.h>

#include <libcamera/control_ids.h>
#include <libcamera/controls.h>

namespace libcamera {

LOG_DEFINE_CATEGORY(IPASoftIspAf)

namespace ipa::softisp::algorithms {

namespace {

constexpr float kMaxLensPosition = 10.0f;
constexpr int32_t kMaxScanSpan = 768;
constexpr int32_t kSlewPerFrame = 12;
constexpr unsigned int kSettleFrames = 3;
constexpr unsigned int kFineSteps = 4;
constexpr uint32_t kMinFocusScore = 4;
constexpr uint32_t kRefocusThresholdPercent = 65;
constexpr unsigned int kRefocusFrameCount = 4;
constexpr unsigned int kRefocusHoldValidFrames = 20;

} /* namespace */

int Af::init([[maybe_unused]] IPAContext &context,
	     [[maybe_unused]] const ValueNode &tuningData)
{
	return 0;
}

int Af::configure(IPAContext &context, const IPAConfigInfo &configInfo)
{
	auto &config = context.configuration.af;
	auto &active = context.activeState.af;

	config = {};
	active = {};

	lensPresent_ = configInfo.lensPresent;
	config.lensPresent = lensPresent_;
	config.activeArea = configInfo.sensorInfo.activeArea;
	config.focusCrop = configInfo.focusCrop;
	if (config.focusCrop.width == 0 || config.focusCrop.height == 0) {
		config.focusCrop = Rectangle(0, 0, configInfo.sensorInfo.activeArea.width,
					     configInfo.sensorInfo.activeArea.height);
	}
	activeArea_ = config.activeArea;
	focusCrop_ = config.focusCrop;

	mode_ = Mode::Manual;
	state_ = State::Idle;
	pauseState_ = PauseState::Running;
	useWindows_ = false;
	windows_.clear();
	scanPositions_.clear();
	scanIndex_ = 0;
	scanBestPos_ = 0;
	scanBestScore_ = 0;
	focusedPos_ = 0;
	focusedScore_ = 0;
	lowScoreCount_ = 0;
	focusedStatsCount_ = 0;
	coarseState_ = CoarseState::Initial;
	scanStep_ = 0;
	scanStartPos_ = 0;
	scanDirection_ = 0;
	lastFocusedPos_ = 0;
	targetPos_ = lensMin_;
	scanTarget_ = lensMin_;
	settleFrames_ = 0;
	waitingForTarget_ = false;
	returningToFocus_ = false;
	finalState_ = State::Idle;
	lastFocusValue_ = 0;

	if (!lensPresent_) {
		LOG(IPASoftIspAf, Debug) << "No focus lens present";
		return 0;
	}

	auto lensCtrl = configInfo.lensControls.find(V4L2_CID_FOCUS_ABSOLUTE);
	if (lensCtrl == configInfo.lensControls.end()) {
		LOG(IPASoftIspAf, Error)
			<< "Missing V4L2_CID_FOCUS_ABSOLUTE control on lens";
		lensPresent_ = false;
		config.lensPresent = false;
		return -EINVAL;
	}

	lensMin_ = lensCtrl->second.min().get<int32_t>();
	lensMax_ = lensCtrl->second.max().get<int32_t>();
	lensMaxDioptres_ = kMaxLensPosition;
	config.lensMin = lensMin_;
	config.lensMax = lensMax_;
	config.lensMaxDioptres = lensMaxDioptres_;

	context.ctrlMap[&controls::AfMode] = ControlInfo(controls::AfModeValues);
	context.ctrlMap[&controls::AfTrigger] = ControlInfo(controls::AfTriggerValues);
	context.ctrlMap[&controls::AfMetering] = ControlInfo(controls::AfMeteringValues);
	context.ctrlMap[&controls::AfWindows] = ControlInfo(
		Rectangle{}, Rectangle(65535, 65535, 65535, 65535),
		std::span<const Rectangle, 1>{ { Rectangle{} } });
	context.ctrlMap[&controls::AfPause] = ControlInfo(controls::AfPauseValues);
	context.ctrlMap[&controls::LensPosition] =
		ControlInfo(0.0f, lensMaxDioptres_, 0.0f);

	scanMin_ = lensMin_;
	scanMax_ = std::min(lensMax_, lensMin_ + kMaxScanSpan);
	lastFocusedPos_ = scanMin_ + (scanMax_ - scanMin_) * 3 / 8;
	active.lensPosition = lensMin_;
	targetPos_ = lensMin_;
	scanTarget_ = lensMin_;

	LOG(IPASoftIspAf, Debug)
		<< "AF configured: lens [" << lensMin_ << ", " << lensMax_
		<< "] max dioptres " << lensMaxDioptres_
		<< " crop " << config.focusCrop;

	return 0;
}

int32_t Af::dioptresToHw(float position) const
{
	const float clamped = std::clamp(position, 0.0f, lensMaxDioptres_);
	const float scale = (lensMax_ - lensMin_) / lensMaxDioptres_;
	return std::clamp(static_cast<int32_t>(std::lround(clamped * scale)),
			  lensMin_, lensMax_);
}

float Af::hwToDioptres(int32_t position) const
{
	if (lensMax_ == lensMin_)
		return 0.0f;
	const float scale = (position - lensMin_) /
			    static_cast<float>(lensMax_ - lensMin_);
	return std::clamp(scale * lensMaxDioptres_, 0.0f, lensMaxDioptres_);
}

void Af::requestLens([[maybe_unused]] IPAContext &context, int32_t position)
{
	targetPos_ = std::clamp(position, lensMin_, lensMax_);
}

void Af::updateLensMotion(IPAContext &context)
{
	if (!lensPresent_)
		return;

	const int32_t current = context.activeState.af.lensPosition;
	if (current == targetPos_ || context.activeState.af.lensRequest)
		return;

	const int32_t delta = std::clamp(targetPos_ - current,
					 -kSlewPerFrame, kSlewPerFrame);
	context.activeState.af.lensRequest = current + delta;
}

void Af::setMode(IPAContext &context, Mode mode)
{
	if (mode_ == mode)
		return;

	mode_ = mode;
	pauseState_ = PauseState::Running;
	cancelScan(context);
	lowScoreCount_ = 0;

	if (mode == Mode::Continuous)
		startScan(context);
}

void Af::cancelScan(IPAContext &context)
{
	scanPositions_.clear();
	scanIndex_ = 0;
	waitingForTarget_ = false;
	returningToFocus_ = false;
	targetPos_ = context.activeState.af.lensPosition;
	if (state_ == State::Scanning)
		state_ = State::Idle;
}

void Af::startScan(IPAContext &context)
{
	const int32_t scanMin = lensMin_;
	const int32_t scanMax = std::min(lensMax_, lensMin_ + kMaxScanSpan);
	const int32_t span = scanMax - scanMin;
	if (span <= 0) {
		state_ = State::Failed;
		return;
	}

	scanMin_ = scanMin;
	scanMax_ = scanMax;
	scanStep_ = std::max<int32_t>(16, span / 8);
	scanPhase_ = ScanPhase::Coarse;
	coarseState_ = CoarseState::Initial;
	scanStartPos_ = std::clamp(lastFocusedPos_, scanMin, scanMax);
	scanBestPos_ = scanStartPos_;
	scanBestScore_ = 0;
	scanDirection_ = 0;
	scanPositions_.clear();
	scanIndex_ = 0;
	lowScoreCount_ = 0;
	focusedStatsCount_ = 0;
	returningToFocus_ = false;
	state_ = State::Scanning;
	scheduleProbe(context, scanStartPos_);
}

void Af::scheduleProbe(IPAContext &context, int32_t position)
{
	scanTarget_ = std::clamp(position, scanMin_, scanMax_);
	waitingForTarget_ = true;
	settleFrames_ = 0;
	requestLens(context, scanTarget_);
}

void Af::startFineScan(IPAContext &context)
{
	const int32_t radius = std::max<int32_t>(1, scanStep_ / 2);
	const int32_t center = scanBestPos_;

	scanPhase_ = ScanPhase::Fine;
	scanPositions_.clear();
	for (unsigned int i = 0; i <= kFineSteps; i++) {
		const int32_t offset = -radius + radius * 2 * static_cast<int32_t>(i) /
							static_cast<int32_t>(kFineSteps);
		const int32_t position = std::clamp(center + offset, scanMin_, scanMax_);
		if (scanPositions_.empty() || scanPositions_.back() != position)
			scanPositions_.push_back(position);
	}

	scanIndex_ = 0;
	scanBestPos_ = center;
	scheduleProbe(context, scanPositions_.front());
}

void Af::advanceScan(IPAContext &context, uint32_t score)
{
	if (scanPhase_ == ScanPhase::Coarse) {
		const int32_t probe = scanTarget_;
		LOG(IPASoftIspAf, Debug)
			<< "AF sample phase " << static_cast<int>(scanPhase_)
			<< " pos " << probe << " score " << score
			<< " best " << scanBestPos_ << ":" << scanBestScore_;

		switch (coarseState_) {
		case CoarseState::Initial:
			scanBestPos_ = probe;
			scanBestScore_ = score;
			scanStartPos_ = probe;
			if (probe + scanStep_ <= scanMax_) {
				scanDirection_ = 1;
				coarseState_ = CoarseState::TestPositive;
				scheduleProbe(context, probe + scanStep_);
			} else if (probe - scanStep_ >= scanMin_) {
				scanDirection_ = -1;
				coarseState_ = CoarseState::TestNegative;
				scheduleProbe(context, probe - scanStep_);
			} else {
				startFineScan(context);
			}
			return;

		case CoarseState::TestPositive:
			if (score > scanBestScore_) {
				scanBestPos_ = probe;
				scanBestScore_ = score;
				scanDirection_ = 1;
				coarseState_ = CoarseState::Climb;
				if (probe + scanStep_ <= scanMax_)
					scheduleProbe(context, probe + scanStep_);
				else
					startFineScan(context);
			} else if (scanStartPos_ - scanStep_ >= scanMin_) {
				scanDirection_ = -1;
				coarseState_ = CoarseState::TestNegative;
				scheduleProbe(context, scanStartPos_ - scanStep_);
			} else {
				startFineScan(context);
			}
			return;

		case CoarseState::TestNegative:
			if (score > scanBestScore_) {
				scanBestPos_ = probe;
				scanBestScore_ = score;
				scanDirection_ = -1;
				coarseState_ = CoarseState::Climb;
				if (probe - scanStep_ >= scanMin_)
					scheduleProbe(context, probe - scanStep_);
				else
					startFineScan(context);
			} else {
				startFineScan(context);
			}
			return;

		case CoarseState::Climb:
			if (score > scanBestScore_) {
				scanBestPos_ = probe;
				scanBestScore_ = score;
				const int32_t next = probe + scanDirection_ * scanStep_;
				if (next >= scanMin_ && next <= scanMax_)
					scheduleProbe(context, next);
				else
					startFineScan(context);
			} else {
				startFineScan(context);
			}
			return;
		}
	}

	if (scanPositions_.empty() || scanIndex_ >= scanPositions_.size())
		return;

	const int32_t probe = scanPositions_[scanIndex_];
	LOG(IPASoftIspAf, Debug)
		<< "AF sample phase " << static_cast<int>(scanPhase_)
		<< " pos " << probe << " score " << score
		<< " best " << scanBestPos_ << ":" << scanBestScore_;

	if (score > scanBestScore_) {
		scanBestScore_ = score;
		scanBestPos_ = probe;
	}

	scanIndex_++;
	if (scanIndex_ < scanPositions_.size())
		scheduleProbe(context, scanPositions_[scanIndex_]);
	else
		finishScan(context);
}

void Af::finishScan(IPAContext &context)
{
	requestLens(context, scanBestPos_);
	focusedPos_ = scanBestPos_;
	focusedScore_ = scanBestScore_;
	lowScoreCount_ = 0;
	focusedStatsCount_ = 0;
	finalState_ = focusedScore_ < kMinFocusScore ? State::Failed : State::Focused;
	if (finalState_ == State::Focused)
		lastFocusedPos_ = focusedPos_;
	waitingForTarget_ = false;
	returningToFocus_ = true;

	LOG(IPASoftIspAf, Debug)
		<< "AF complete: position " << focusedPos_
		<< " score " << focusedScore_
		<< " state " << static_cast<int>(finalState_);
}

void Af::setWindows(const std::span<const Rectangle> &windows)
{
	windows_.clear();
	for (const Rectangle &rect : windows) {
		if (rect.width == 0 || rect.height == 0)
			continue;
		windows_.push_back({ rect });
	}
}

bool Af::windowsChanged(const std::span<const Rectangle> &windows) const
{
	std::vector<Rectangle> rects;
	for (const Rectangle &rect : windows) {
		if (rect.width == 0 || rect.height == 0)
			continue;
		rects.push_back(rect);
	}
	if (rects.size() != windows_.size())
		return true;
	for (size_t i = 0; i < rects.size(); i++) {
		if (rects[i].x != windows_[i].rect.x ||
		    rects[i].y != windows_[i].rect.y ||
		    rects[i].width != windows_[i].rect.width ||
		    rects[i].height != windows_[i].rect.height)
			return true;
	}
	return false;
}

uint32_t Af::focusScore(const SwIspStats &stats) const
{
	const Rectangle &crop = focusCrop_;
	if (crop.width == 0 || crop.height == 0)
		return 0;

	std::vector<Rectangle> windows;
	if (useWindows_ && !windows_.empty()) {
		for (const auto &window : windows_) {
			const Rectangle &rect = window.rect;
			const int32_t left = std::max<int32_t>(rect.x, crop.x);
			const int32_t top = std::max<int32_t>(rect.y, crop.y);
			const int32_t right = std::min<int32_t>(rect.x + rect.width,
								crop.x + crop.width);
			const int32_t bottom = std::min<int32_t>(rect.y + rect.height,
								 crop.y + crop.height);
			if (right <= left || bottom <= top)
				continue;
			windows.emplace_back(left, top, right - left, bottom - top);
		}
	}
	if (windows.empty()) {
		/* 默认对焦区域：画面中央二分之一宽、三分之一高。 */
		windows.emplace_back(crop.x + crop.width / 4,
				     crop.y + crop.height / 3,
				     crop.width / 2, crop.height / 3);
	}

	constexpr unsigned int gridWidth = SwIspStats::kFocusGridWidth;
	constexpr unsigned int gridHeight = SwIspStats::kFocusGridHeight;
	const double cropX0 = crop.x;
	const double cropY0 = crop.y;
	const double cropW = crop.width;
	const double cropH = crop.height;
	const double cellW = cropW / gridWidth;
	const double cellH = cropH / gridHeight;

	double weightedSum = 0.0;
	double weightSum = 0.0;
	for (unsigned int row = 0; row < gridHeight; row++) {
		const double cy0 = cropY0 + row * cellH;
		const double cy1 = cy0 + cellH;
		for (unsigned int col = 0; col < gridWidth; col++) {
			const double cx0 = cropX0 + col * cellW;
			const double cx1 = cx0 + cellW;
			double weight = 0.0;
			for (const Rectangle &win : windows) {
				const double wx0 = win.x;
				const double wy0 = win.y;
				const double wx1 = win.x + win.width;
				const double wy1 = win.y + win.height;
				const double overlapX = std::max(0.0, std::min(cx1, wx1) -
								      std::max(cx0, wx0));
				const double overlapY = std::max(0.0, std::min(cy1, wy1) -
								      std::max(cy0, wy0));
				weight += overlapX * overlapY;
			}
			if (weight <= 0.0)
				continue;
			const uint32_t cell = stats.focusGrid[row * gridWidth + col];
			weightedSum += cell * weight;
			weightSum += weight;
		}
	}

	if (weightSum <= 0.0)
		return 0;
	const double score = weightedSum / weightSum;
	if (score <= 0.0)
		return 0;
	if (score >= static_cast<double>(std::numeric_limits<uint32_t>::max()))
		return std::numeric_limits<uint32_t>::max();
	return static_cast<uint32_t>(score + 0.5);
}

void Af::queueRequest(IPAContext &context, [[maybe_unused]] const uint32_t frame,
		      [[maybe_unused]] IPAFrameContext &frameContext,
		      const ControlList &controls)
{
	const auto afMode = controls.get(controls::AfMode);
	const auto afTrigger = controls.get(controls::AfTrigger);
	const auto afPause = controls.get(controls::AfPause);
	const auto afMetering = controls.get(controls::AfMetering);
	const auto afWindows = controls.get(controls::AfWindows);
	const auto lensPosition = controls.get(controls::LensPosition);

	if (!lensPresent_)
		return;

	bool windowChanged = false;
	if (afMetering) {
		const bool useWindows = afMetering.value() == controls::AfMeteringWindows;
		if (useWindows != useWindows_) {
			useWindows_ = useWindows;
			windowChanged = true;
		}
	}
	if (afWindows) {
		const auto windows = afWindows.value();
		if (windowsChanged(windows)) {
			setWindows(windows);
			windowChanged = true;
		}
	}

	bool modeChanged = false;
	if (afMode) {
		Mode mode = static_cast<Mode>(afMode.value());
		if (mode != mode_) {
			setMode(context, mode);
			modeChanged = true;
		}
	}

	if (afTrigger && mode_ == Mode::Auto) {
		if (afTrigger.value() == controls::AfTriggerStart) {
			if (state_ != State::Scanning)
				startScan(context);
		} else if (afTrigger.value() == controls::AfTriggerCancel) {
			if (state_ == State::Scanning)
				cancelScan(context);
		}
	}

	if (afPause && mode_ == Mode::Continuous) {
		switch (afPause.value()) {
		case controls::AfPauseImmediate:
			pauseState_ = PauseState::Paused;
			if (state_ == State::Scanning) {
				cancelScan(context);
				state_ = focusedScore_ ? State::Focused : State::Idle;
			}
			break;
		case controls::AfPauseDeferred:
			pauseState_ = state_ == State::Scanning ? PauseState::Pausing
							       : PauseState::Paused;
			break;
		case controls::AfPauseResume:
			if (pauseState_ != PauseState::Running) {
				pauseState_ = PauseState::Running;
				if (state_ != State::Focused)
					startScan(context);
			}
			break;
		default:
			break;
		}
	}

	if (mode_ == Mode::Manual && lensPosition) {
		const int32_t hw = dioptresToHw(lensPosition.value());
		const auto &active = context.activeState.af;
		if (hw != active.lensPosition || !active.lensRequest ||
		    *active.lensRequest != hw)
			requestLens(context, hw);
	}

	if (windowChanged && mode_ == Mode::Continuous && !modeChanged &&
	    pauseState_ == PauseState::Running)
		startScan(context);
}

void Af::process(IPAContext &context, const uint32_t frame,
		 [[maybe_unused]] IPAFrameContext &frameContext,
		 const SwIspStats *stats, ControlList &metadata)
{
	if (lensPresent_) {
		updateLensMotion(context);
		const int32_t current = context.activeState.af.lensPosition;

		if (returningToFocus_ && current == targetPos_) {
			state_ = finalState_;
			returningToFocus_ = false;
			if (pauseState_ == PauseState::Pausing)
				pauseState_ = PauseState::Paused;
			focusedStatsCount_ = 0;
		}

		if (state_ == State::Scanning && waitingForTarget_) {
			if (current == scanTarget_) {
				if (++settleFrames_ >= kSettleFrames)
					waitingForTarget_ = false;
			} else {
				settleFrames_ = 0;
			}
		}

		if (stats->focusValid) {
			const uint32_t score = focusScore(*stats);
			lastFocusValue_ = score;
			LOG(IPASoftIspAf, Debug)
				<< "AF frame " << frame << " pos " << current
				<< " target " << targetPos_ << " score " << score
				<< " state " << static_cast<int>(state_)
				<< " waiting " << waitingForTarget_;

			if (state_ == State::Scanning && !waitingForTarget_ &&
			    !returningToFocus_) {
				advanceScan(context, score);
			} else if (state_ == State::Focused &&
				   mode_ == Mode::Continuous &&
				   pauseState_ == PauseState::Running &&
				   current == targetPos_) {
				focusedStatsCount_++;
				if (focusedStatsCount_ >= kRefocusHoldValidFrames &&
				    focusedScore_ > 0 &&
				    score * 100 < focusedScore_ * kRefocusThresholdPercent) {
					if (++lowScoreCount_ >= kRefocusFrameCount) {
						LOG(IPASoftIspAf, Debug)
							<< "Focus dropped, rescanning";
						startScan(context);
					}
				} else if (focusedScore_ == 0 ||
					   score * 100 >= focusedScore_ * kRefocusThresholdPercent) {
					lowScoreCount_ = 0;
				}
			}
		}

		metadata.set(controls::AfMode, static_cast<int32_t>(mode_));
		metadata.set(controls::AfState, static_cast<int32_t>(state_));
		metadata.set(controls::AfPauseState, static_cast<int32_t>(pauseState_));
		metadata.set(controls::LensPosition,
			     hwToDioptres(context.activeState.af.lensPosition));
		metadata.set(controls::FocusFoM,
			     static_cast<int32_t>(std::min<uint32_t>(
				     lastFocusValue_,
				     static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))));
	}
}

REGISTER_IPA_ALGORITHM(Af, "Af")

} /* namespace ipa::softisp::algorithms */

} /* namespace libcamera */
