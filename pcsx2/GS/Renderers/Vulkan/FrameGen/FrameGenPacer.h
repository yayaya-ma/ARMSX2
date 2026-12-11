// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported from Eden (eden-emu PR #4263), src/video_core/renderer_vulkan/present/frame_gen_pacer.h.
// Logic unchanged; only the scalar aliases and settings accessors are ours. See FrameGenTypes.h.

#pragma once

#include "FrameGenTypes.h"

#include <chrono>
#include <optional>

namespace Vulkan
{
	struct FrameGenPlan
	{
		size_t generations{};
		bool warm{};
	};

	/// Step 3i (measurement only): which branch of Plan() produced the
	/// answer. Every early return in Plan() reads as "zero generations" to
	/// the caller, but they mean very different things — a burst rejection
	/// is the pacer working as designed, a stabilisation window is one bad
	/// interval taxing the next second of frames — so the zeros are worth
	/// attributing instead of lumping together.
	enum class FrameGenPacerZero
	{
		None,         ///< generations were issued (or the fixed path returned its limit)
		Ceiling,      ///< capacity / settings allowed nothing; the pacer reset itself
		First,        ///< no previous frame to measure an interval against
		NonPositive,  ///< the measured interval was not positive; stabilising
		Slow,         ///< the measured interval implies under 10 fps; stabilising
		Burst,        ///< the frame arrived far inside the smoothed interval
		Stabilizing,  ///< still inside a stabilisation window an earlier frame opened
		FixedZero,    ///< fixed-multiplier path, but the configured limit was zero
		TargetBudget, ///< target-rate path: no budget, or the target needs no extra output yet
		TargetCredit, ///< target-rate path: the output credit did not reach a whole extra frame
		Unavailable,  ///< FrameGen never reached the pacer (set by FrameGen, not Plan)
	};

	/// A snapshot of one Plan() call's decision, for windowed diagnostics.
	/// Written by Plan() on every call and read once by the caller. It
	/// carries no behaviour: Plan() would decide identically without it.
	struct FrameGenPacerDiag
	{
		FrameGenPacerZero zero = FrameGenPacerZero::None;
		size_t generations = 0; ///< what Plan() returned
		size_t ceiling = 0;     ///< the capacity ceiling the call worked under
		size_t limit = 0;       ///< the generation limit in force at the decision
		f32 target_rate = 0.0f; ///< the target the call worked under (0 = fixed multiplier)
		f32 interval_ms = 0.0f; ///< the raw interval the call measured
		f32 smoothed_ms = 0.0f; ///< the smoothed interval at the decision point
		bool has_interval = false; ///< interval_ms / smoothed_ms are meaningful
		bool early_exit = false;   ///< Step 3j: this call released a stabilisation window early
	};

	/// Decides how many frames to interpolate for the frame about to be presented.
	///
	/// The naive alternative — always generate LsfgMultiplier-1 frames — is what makes frame
	/// generation feel worse than no frame generation on a game whose rendered rate moves. This
	/// watches the real cadence and adapts: it smooths the measured interval, ignores bursts,
	/// stabilises after a stall, and probes the generation count upward only while the output is
	/// short of target, backing off with an escalating delay when a probe makes things worse.
	class FrameGenPacer
	{
	public:
		[[nodiscard]] FrameGenPlan Plan(size_t capacity);

		void Reset();

		/// Step 3i: the most recent Plan() call's decision record.
		[[nodiscard]] const FrameGenPacerDiag& Diag() const { return diag; }

	private:
		using Clock = std::chrono::steady_clock;

		void Stabilize(Clock::time_point now);
		void DeferEvaluations(Clock::duration amount);
		void UpdateLimit(Clock::time_point now, f32 base_rate, f32 target_rate, size_t ceiling);

		std::optional<Clock::time_point> last_frame;
		std::optional<Clock::time_point> stable_until;
		std::optional<Clock::time_point> stable_since; ///< Step 3j: when the current stabilisation episode began
		u32 stable_normal_streak{};                    ///< Step 3j: consecutive in-band intervals inside the window
		std::optional<Clock::time_point> probe_until;
		std::optional<Clock::time_point> next_probe;
		std::optional<Clock::time_point> deficit_since;
		f32 smoothed_interval{};
		f32 output_credit{};
		f32 probe_base_rate{};
		f32 unloaded_base_rate{};
		size_t issued_generations{};
		size_t probe_previous_limit{};
		size_t limit{};
		u32 probe_failures{};
		FrameGenPacerDiag diag;
	};
} // namespace Vulkan
