// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported from Eden (eden-emu PR #4263). The pacing algorithm is unchanged — only the three
// settings reads are remapped onto GSConfig via FrameGenSettings. Keeping it verbatim is
// deliberate: this is subtle control logic and staying diffable against upstream is worth more
// than restyling it to PCSX2's brace conventions.

#include <algorithm>
#include <cmath>
#include <utility>

#include "FrameGenPacer.h"

namespace Vulkan {

namespace {

using Clock = std::chrono::steady_clock;

constexpr f32 INTERVAL_SMOOTHING = 0.25f;
constexpr f32 MINIMUM_BASE_RATE = 10.0f;
constexpr f32 BURST_CADENCE_RATIO = 3.0f;
constexpr f32 BURST_TARGET_RATIO = 2.0f;
constexpr f32 PROBE_THROUGHPUT_TOLERANCE = 0.95f;
constexpr f32 PROBE_BASE_COLLAPSE_RATIO = 0.70f;
constexpr f32 PROBE_MARGINAL_GAIN = 1.15f;
constexpr f32 TARGET_SATISFIED_RATIO = 0.95f;
constexpr f32 UNLOADED_BASE_RETENTION = 0.75f;
constexpr f32 CREDIT_EPSILON = 1.0e-4f;
constexpr u32 MAX_PROBE_FAILURES = 4;

constexpr auto STABILIZATION_DURATION = std::chrono::seconds(1);
constexpr u32 STABILIZATION_EARLY_EXIT_FRAMES = 3;
constexpr auto STABILIZATION_MAX_DURATION = std::chrono::seconds(2);
constexpr auto PROBE_DURATION = std::chrono::seconds(1);
constexpr auto DEFICIT_DURATION = std::chrono::seconds(1);
constexpr auto PROBE_STEP_DELAY = std::chrono::milliseconds(250);

[[nodiscard]] Clock::duration ProbeBackoff(u32 failures) {
    switch (failures) {
    case 1:
        return std::chrono::seconds(5);
    case 2:
        return std::chrono::seconds(15);
    case 3:
        return std::chrono::seconds(30);
    default:
        return std::chrono::seconds(60);
    }
}

} // Anonymous namespace

FrameGenPlan FrameGenPacer::Plan(size_t capacity) {
    const size_t ceiling = std::min(capacity, FrameGenSettings::MaxGenerations());
    // Step 3i: a fresh decision record for this call. Everything below
    // only writes into it; no branch reads it, so no decision can change.
    diag = {};
    diag.ceiling = ceiling;
    diag.target_rate = FrameGenSettings::TargetRate();
    if (ceiling == 0) {
        diag.zero = FrameGenPacerZero::Ceiling;
        Reset();
        return {};
    }

    const Clock::time_point now = Clock::now();
    const size_t previous_generations = std::exchange(issued_generations, 0);
    if (!last_frame) {
        diag.zero = FrameGenPacerZero::First;
        last_frame = now;
        return {};
    }

    const Clock::duration interval = now - *last_frame;
    const f32 interval_seconds = std::chrono::duration<f32>(interval).count();
    last_frame = now;
    // Step 3i: the raw interval, and the smoothed value as it stands
    // before this call touches it (the two Stabilize branches below
    // decide on exactly this pair; Stabilize itself zeroes the member).
    diag.has_interval = true;
    diag.interval_ms = interval_seconds * 1000.0f;
    diag.smoothed_ms = smoothed_interval * 1000.0f;

    if (interval_seconds <= 0.0f) {
        diag.zero = FrameGenPacerZero::NonPositive;
        Stabilize(now);
        return {};
    }

    const f32 target_rate = FrameGenSettings::TargetRate();

    if (interval_seconds > 1.0f / MINIMUM_BASE_RATE) {
        diag.zero = FrameGenPacerZero::Slow;
        Stabilize(now);
        return {};
    }

    // ★ Update the smoothed interval BEFORE the burst check, not after it.
    // In the original order a hitch drags the average up (one 100 ms frame
    // moves it from 16.7 ms to ~37 ms), the burst threshold (3x the smoothed
    // rate) then falls below the game's steady frame rate, and every normal
    // frame is classified as a burst — which returns early, so the average
    // is never updated again and the pacer refuses generations forever
    // until the game happens to run slower than the poisoned threshold.
    // Feeding every frame into the average first keeps the estimate able to
    // recover within a few frames; a genuine burst (several frames inside
    // one smoothed interval) still trips the check.
    smoothed_interval = smoothed_interval > 0.0f
                            ? smoothed_interval +
                                  (interval_seconds - smoothed_interval) * INTERVAL_SMOOTHING
                            : interval_seconds;
    // Step 3i: from here on, decisions are made against the updated
    // smoothed interval (and the limit as it stands).
    diag.smoothed_ms = smoothed_interval * 1000.0f;
    diag.limit = limit;

    if (smoothed_interval > 0.0f) {
        f32 burst_threshold = BURST_CADENCE_RATIO / smoothed_interval;
        if (target_rate > 0.0f) {
            burst_threshold = std::max(burst_threshold, target_rate * BURST_TARGET_RATIO);
        }
        if (1.0f / interval_seconds > burst_threshold) {
            diag.zero = FrameGenPacerZero::Burst;
            // Step 3j: a burst is not a normal-band interval; it breaks
            // the run counted towards the stabilisation early exit.
            stable_normal_streak = 0;
            DeferEvaluations(interval);
            output_credit = 0.0f;
            return {};
        }
    }

    if (previous_generations == 0) {
        const f32 measured = 1.0f / smoothed_interval;
        unloaded_base_rate =
            unloaded_base_rate > 0.0f
                ? unloaded_base_rate + (measured - unloaded_base_rate) * INTERVAL_SMOOTHING
                : measured;
    }

    if (stable_until) {
        bool release = now >= *stable_until;
        bool early = false;
        if (!release) {
            // Step 3j: the full second is a tax every stall collects on
            // the ~35 frames that follow it, and with a >100 ms interval
            // arriving every ~2 s the window — not the stall — is what
            // covers the session (step 3i measured zstab at ~90% of all
            // calls, from only ~5 zslow per 10 s window). Leave early
            // once the cadence has demonstrably recovered:
            // STABILIZATION_EARLY_EXIT_FRAMES intervals in a row inside
            // the normal band. The band is the factor-of-
            // BURST_CADENCE_RATIO window around the smoothed interval;
            // its fast side (interval >= smoothed/3) was already
            // enforced by the burst check above and its outer side
            // (interval <= 100 ms) by the Slow branch, so only the slow
            // side is tested here. The smoothed interval survives the
            // exit — unlike Stabilize, which zeroes it — because it was
            // rebuilt from the recovering cadence and is the estimate
            // normal operation resumes with.
            if (interval_seconds < smoothed_interval * BURST_CADENCE_RATIO) {
                early = ++stable_normal_streak >= STABILIZATION_EARLY_EXIT_FRAMES;
            } else {
                stable_normal_streak = 0;
            }
            // Safety valve: re-fired Stabilize calls and deferred
            // deadlines can chain a window past its nominal second
            // indefinitely (a slow interval every other frame never
            // builds the streak, yet keeps extending the window). Cap
            // the whole episode at twice the nominal duration, counted
            // from the Stabilize call that opened it.
            if (!early && stable_since && now - *stable_since >= STABILIZATION_MAX_DURATION) {
                early = true;
            }
            release = early;
        }
        if (!release) {
            diag.zero = FrameGenPacerZero::Stabilizing;
            return {};
        }
        stable_until.reset();
        stable_since.reset();
        stable_normal_streak = 0;
        diag.early_exit = early;
    }

    if (target_rate == 0.0f) {
        limit = std::min(FrameGenSettings::Generations(), ceiling);
        output_credit = 0.0f;
        issued_generations = limit;
        diag.limit = limit;
        diag.generations = limit;
        diag.zero = limit > 0 ? FrameGenPacerZero::None : FrameGenPacerZero::FixedZero;
        return {.generations = limit, .warm = limit > 0};
    }

    UpdateLimit(now, 1.0f / smoothed_interval, target_rate, ceiling);
    diag.limit = limit;

    const size_t allowed = std::min(limit, ceiling);
    const f32 desired_outputs = smoothed_interval * target_rate;
    if (allowed == 0 || desired_outputs <= 1.0f) {
        diag.zero = FrameGenPacerZero::TargetBudget;
        output_credit = 0.0f;
        return {};
    }

    output_credit += desired_outputs;
    const size_t outputs =
        std::max<size_t>(1, static_cast<size_t>(std::floor(output_credit + CREDIT_EPSILON)));
    const size_t generations = std::min(outputs - 1, allowed);

    output_credit -= static_cast<f32>(generations + 1);
    if (output_credit < 0.0f) {
        output_credit = 0.0f;
    } else if (generations == allowed && output_credit >= 1.0f) {
        output_credit = std::fmod(output_credit, 1.0f);
    }

    issued_generations = generations;
    diag.generations = generations;
    diag.zero = generations > 0 ? FrameGenPacerZero::None : FrameGenPacerZero::TargetCredit;
    return {.generations = generations, .warm = true};
}

void FrameGenPacer::UpdateLimit(Clock::time_point now, f32 base_rate, f32 target_rate,
                                size_t ceiling) {
    limit = std::min(limit, ceiling);

    if (probe_until) {
        if (now < *probe_until) {
            return;
        }
        probe_until.reset();
        output_credit = 0.0f;

        const f32 previous_output =
            std::min(target_rate, probe_base_rate * static_cast<f32>(probe_previous_limit + 1));
        const f32 current_output =
            std::min(target_rate, base_rate * static_cast<f32>(limit + 1));

        const bool throughput_regressed =
            current_output < previous_output * PROBE_THROUGHPUT_TOLERANCE;
        const bool collapsed_for_marginal_gain =
            base_rate < probe_base_rate * PROBE_BASE_COLLAPSE_RATIO &&
            current_output < previous_output * PROBE_MARGINAL_GAIN;
        const bool emulation_slowed = unloaded_base_rate > 0.0f &&
                                      base_rate < unloaded_base_rate * UNLOADED_BASE_RETENTION;

        if (throughput_regressed || collapsed_for_marginal_gain || emulation_slowed) {
            limit = probe_previous_limit;
            probe_failures = std::min(probe_failures + 1, MAX_PROBE_FAILURES);
            next_probe = now + ProbeBackoff(probe_failures);
            deficit_since.reset();
            return;
        }

        probe_failures = 0;
        next_probe = now + PROBE_STEP_DELAY;
    }

    if (base_rate * static_cast<f32>(limit + 1) >= target_rate * TARGET_SATISFIED_RATIO ||
        limit >= ceiling) {
        deficit_since.reset();
        return;
    }

    if (!deficit_since) {
        deficit_since = now;
        return;
    }
    if (now - *deficit_since < DEFICIT_DURATION) {
        return;
    }
    if (next_probe && now < *next_probe) {
        return;
    }

    probe_previous_limit = limit;
    probe_base_rate = base_rate;
    ++limit;
    probe_until = now + PROBE_DURATION;
    deficit_since.reset();
    output_credit = 0.0f;
}

void FrameGenPacer::DeferEvaluations(Clock::duration amount) {
    const auto defer = [amount](std::optional<Clock::time_point>& deadline) {
        if (deadline) {
            *deadline += amount;
        }
    };
    defer(stable_until);
    defer(probe_until);
    defer(next_probe);
    deficit_since.reset();
}

void FrameGenPacer::Stabilize(Clock::time_point now) {
    // Step 3j: an episode starts at the first Stabilize call that finds
    // no episode running; re-fires inside an episode keep the original
    // start, so the episode cap in Plan() measures the whole lockout,
    // not the latest extension. A fresh stall also breaks any run of
    // normal intervals counted towards the early exit.
    if (!stable_since) {
        stable_since = now;
    }
    stable_normal_streak = 0;
    stable_until = now + STABILIZATION_DURATION;
    probe_until.reset();
    deficit_since.reset();
    smoothed_interval = 0.0f;
    output_credit = 0.0f;
}

void FrameGenPacer::Reset() {
    last_frame.reset();
    stable_until.reset();
    stable_since.reset();
    stable_normal_streak = 0;
    probe_until.reset();
    next_probe.reset();
    deficit_since.reset();
    smoothed_interval = 0.0f;
    output_credit = 0.0f;
    probe_base_rate = 0.0f;
    unloaded_base_rate = 0.0f;
    issued_generations = 0;
    probe_previous_limit = 0;
    limit = 0;
    probe_failures = 0;
}

} // namespace Vulkan