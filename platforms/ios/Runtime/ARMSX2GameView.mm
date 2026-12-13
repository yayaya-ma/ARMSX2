// ARMSX2GameView.mm — the game render view and its Metal layer
// SPDX-License-Identifier: GPL-3.0+

#import <UIKit/UIKit.h>
#import <QuartzCore/CABase.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "common/CocoaTools.h"
#include "common/Console.h"
#include "pcsx2/Host.h"
#include "pcsx2/GS/GS.h"
#include "pcsx2/ImGui/ImGuiManager.h"

#import "ARMSX2GameView.h"

// LSFG step 3w (two-layer split, slices a+b): the generated-frame view.
// CAMetalLayer-backed exactly like the game view, so Core Animation gives
// it a drawable pool of its own (maximumDrawableCount=3, measured in step
// 3v). Generated frames present into this layer while real frames keep
// presenting into the game view's layer below it, halving each pool's
// demand from two drawables per frame to one. It is a subview of the game
// view so it stays below the external touch/UI overlays by construction,
// and it never takes touches itself. Through slice b it stays hidden:
// the slice only measures whether the production period shrinks when the
// generated presents leave the real frame's pool, so the screen shows
// real frames only. Step 3z (slice c) adds the hidden toggle below:
// while generation presents through the second chain, the display link
// unhides this view for the generated frame's refresh slot and hides it
// again for the real frame's, so the two layers alternate on screen at
// the panel rate. Production reached 60 fps / 120 presents per second
// with the layer hidden (step 3y, Build #64); the toggle is purely a
// display-side phase decision and never feeds back into production, so
// its worst failure is a visual repeat or skip, not a stall. N-layer
// slice 3 generalises the toggle to multiplier slots over up to three
// generated views (x3/x4), still exclusive-hidden, still read-only
// against production.
@interface ARMSX2GenView : UIView
@end

@implementation ARMSX2GenView
+ (Class)layerClass { return [CAMetalLayer class]; }
@end

// LSFG step 3z (two-layer display sync, slice c): shared toggle state.
// Written from the GS thread (enabled, on Initialize/Shutdown) and the
// presenter thread (last generated present issue time), read from the
// main thread's display-link tick. Atomics only — the tick must never
// block on, or be blocked by, the production threads, and a torn or
// one-refresh-stale read costs at most a visual repeat/skip.
namespace {
// N-layer slice 3: the toggle state is sized for the maximum
// generated-layer count (multiplier cap 4, so 3 generated layers).
// The presenter notes each generated present's issue time under its
// layer index; the tick phases against index 0, the head of the
// back-to-back present group issued once per produced frame, and
// the enabled count (multiplier - 1) says how many layers the
// N-slot phase decision alternates.
constexpr unsigned kMaxGenLayers = 3;
std::atomic<bool> s_gen_toggle_enabled{false};
std::atomic<unsigned> s_gen_toggle_layer_count{0};
// CACurrentMediaTime base. Only index 0 (the present group's head)
 // is read by the tick; the other slots are noted for symmetry and
 // future phase work.
std::atomic<double> s_last_gen_present_time[kMaxGenLayers]{};
} // namespace

namespace CocoaTools {
void SetGenLayerDisplayToggleEnabled(bool enabled, unsigned gen_layer_count) {
    // Count before enabled, so a tick never sees "enabled, count 0".
    s_gen_toggle_layer_count.store(enabled ? gen_layer_count : 0, std::memory_order_relaxed);
    s_gen_toggle_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        for (auto& t : s_last_gen_present_time)
            t.store(0.0, std::memory_order_relaxed);
    }
}
void NoteGenFramePresented(unsigned index) {
    if (index < kMaxGenLayers)
        s_last_gen_present_time[index].store(CACurrentMediaTime(), std::memory_order_relaxed);
}
} // namespace CocoaTools

@interface ARMSX2GameView () {
    // N-layer slice 3 toggle state (main thread only): visible-tick
    // count per generated layer, the smoothed production-period
    // estimate the slot phase divides by the multiplier (0 until
    // measured), and the last present-group head time seen, from
    // which successive production periods are measured.
    NSUInteger _armsx2GenToggleVisibleTicks[kMaxGenLayers];
    double _armsx2GenPeriodEstimate;
    double _armsx2GenLastGroupTime;
    // Phase-tune slice: monotonic guard and repeat/skip diagnostics.
    // The last group/slot actually shown, so the slot decision can
    // refuse to step backwards within one production group and the
    // dev log can count estimated repeats/skips/backwards steps.
    double _armsx2GenShownGroupTime;
    NSInteger _armsx2GenShownSlot; // 0..count-1 generated, count = real, -1 = none yet
}
@property (nonatomic, strong) CADisplayLink *armsx2FrameRateLink;
// Generated views by layer index, created on demand up to the
// highest index requested (index 0 at x2, up to 2 at x4).
@property (nonatomic, strong) NSMutableArray<ARMSX2GenView *> *armsx2GenViews;
// Step 3z toggle counters (main thread only), dev-logged and reset
// every ~1200 enabled ticks so a verbose session log shows the toggle
// actually alternating at refresh cadence without flooding it.
@property (nonatomic) NSUInteger armsx2GenToggleTicks;
@property (nonatomic) NSUInteger armsx2GenToggleChanges;
@property (nonatomic) NSUInteger armsx2GenToggleStaleTicks;
// Phase-tune slice diagnostics (dev log only): estimated repeated
// slots, skipped slots and backwards steps in the shown sequence.
@property (nonatomic) NSUInteger armsx2GenToggleRepeatTicks;
@property (nonatomic) NSUInteger armsx2GenToggleSkipSlots;
@property (nonatomic) NSUInteger armsx2GenToggleBackSteps;
@end

#pragma mark - ARMSX2GameView
@implementation ARMSX2GameView
+ (Class)layerClass { return [CAMetalLayer class]; }
- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        // LSFG step 3v experiment (REVERTED): presentsWithTransaction=YES
        // was tried here to see whether transaction-synchronized presents
        // release drawables on a faster schedule than the default path
        // (~37.5 ms release latency across a 3-drawable pool caps LSFG at
        // ~80 presents/s). On device (Build #60) it collapsed production
        // to ~5 fps with ~1 s vending blocks (big=10/window): presents
        // only take effect at CATransaction commit, and commits are not
        // driven at present cadence, so drawables were held far longer.
        // The flag stays at its default (NO). The layer-property logging
        // in CocoaTools::CreateMetalLayer is kept; it measured
        // maximumDrawableCount=3 and allowsNextDrawableTimeout=1, and
        // showed MoltenVK flipping framebufferOnly 1->0 while leaving
        // presentsWithTransaction alone.
        _armsx2GenShownSlot = -1;
        [self armsx2ApplyNativeContentScale];
        [self armsx2EnsureGenView];
    }
    return self;
}
- (UIView *)armsx2GenViewAtIndex:(NSUInteger)index {
    if (index >= kMaxGenLayers)
        return nil;
    [self armsx2EnsureGenViewAtIndex:index];
    return self.armsx2GenViews[index];
}
- (void)armsx2EnsureGenView {
    [self armsx2EnsureGenViewAtIndex:0];
}
- (void)armsx2EnsureGenViewAtIndex:(NSUInteger)index {
    if (!self.armsx2GenViews)
        self.armsx2GenViews = [NSMutableArray array];
    if (index < self.armsx2GenViews.count)
        return;
    // Create every layer up to the requested index, in order, so
    // z-order is index order (higher index on top). Display control
    // is by exclusive hidden toggling, not z-order; stacking only
    // decides which layer wins if a toggle lands a tick late.
    while (self.armsx2GenViews.count <= index) {
        ARMSX2GenView *gen = [[ARMSX2GenView alloc] initWithFrame:self.bounds];
        gen.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        gen.userInteractionEnabled = NO;
        gen.opaque = YES;
        gen.backgroundColor = [UIColor blackColor];
        gen.hidden = YES;
        [self addSubview:gen];
        [self.armsx2GenViews addObject:gen];
    }
    [self armsx2ApplyNativeContentScale];
}
- (void)didMoveToWindow {
    [super didMoveToWindow];
    [self armsx2ApplyNativeContentScale];
    [self setNeedsLayout];
    [self armsx2UpdateFrameRateLink];
}
- (void)dealloc {
    [_armsx2FrameRateLink invalidate];
}
// While this view is in a window, hold a display link that asks Core
// Animation for the panel's ProMotion rate. The GS thread presents to this
// view's CAMetalLayer directly and never drives a display link of its own,
// so without an explicit request the system keeps the app at 60 Hz — which
// silently caps LSFG frame generation at 60 displayed frames no matter the
// multiplier. CADisableMinimumFrameDurationOnPhone in the app's Info.plist
// covers a standalone install, but a LiveContainer guest runs under the
// host's plist, so the request has to happen in-process as well. The
// link's frame rate range is the point; its tick also drives the LSFG
// generated-layer display toggle below.
- (void)armsx2UpdateFrameRateLink {
    if (self.window) {
        if (!self.armsx2FrameRateLink) {
            CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self
                                                              selector:@selector(armsx2FrameRateLinkTick:)];
            // Pinned, not a range: with headroom in the range Core Animation
            // adapts the granted rate down toward the presented cadence,
            // which for a 60 fps game with generation lands near 80 Hz and
            // back-pressures the VM below full speed. A pinned request is
            // also what the frontend's own UI frame-rate settings apply.
            link.preferredFrameRateRange = CAFrameRateRangeMake(120.0, 120.0, 120.0);
            [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
            self.armsx2FrameRateLink = link;
        }
        self.armsx2FrameRateLink.paused = NO;
    } else {
        // Invalidate rather than pause: the link retains its target
        // and the run loop retains the link, so a paused link would
        // keep this view alive forever and dealloc unreachable. The
        // link is recreated on the next move into a window.
        [self.armsx2FrameRateLink invalidate];
        self.armsx2FrameRateLink = nil;
    }
}
- (void)armsx2FrameRateLinkTick:(CADisplayLink *)link {
    // LSFG step 3z (slice c), generalised to N slots by N-layer
    // slice 3: alternate the generated layers on screen. The link is
    // pinned to 120 Hz, so each tick decides visibility for the frame
    // displayed at link.targetTimestamp. Generated and real presents
    // are issued back to back once per produced frame (no pacing
    // since step 3y — its 125/s issue cap was the period floor), so
    // the phase reference is the present group's head issue time
    // (generated layer 0, noted by the presenter under its index).
    // One production period divides into multiplier slots: generated
    // layers 0..count-1 own the first slots in display order, the
    // real frame underneath owns the last, exposed by hiding every
    // generated layer. The period is measured from successive group
    // heads (smoothed), not assumed to sit on the refresh grid, so
    // 60 fps x4 picks every other generated frame at the panel rate
    // and 30 fps x4 lands one slot per refresh; until measured it
    // defaults to multiplier refresh intervals, which at x2 is
    // exactly the step 3z two-slot decision. No pacing is
    // reintroduced: the toggle only reads timestamps, it never holds
    // a present back, so the issue rate — and with it production —
    // is exactly what step 3y measured. Phase drift or a late
    // drawable shows up as one repeated or skipped generated frame,
    // nothing worse; the gate never waits on this.
    if (self.armsx2GenViews.count == 0)
        return;
    NSInteger showIndex = -1; // -1: real frame only
    unsigned layerCount = 0;
    if (s_gen_toggle_enabled.load(std::memory_order_relaxed)) {
        layerCount = s_gen_toggle_layer_count.load(std::memory_order_relaxed);
        if (layerCount > kMaxGenLayers)
            layerCount = kMaxGenLayers;
        double interval = link.targetTimestamp - link.timestamp;
        if (!(interval > 0.0) || interval > 0.05)
            interval = 1.0 / 120.0;
        const double groupTime = s_last_gen_present_time[0].load(std::memory_order_relaxed);
        if (groupTime > 0.0 && groupTime != _armsx2GenLastGroupTime) {
            if (_armsx2GenLastGroupTime > 0.0) {
                const double delta = groupTime - _armsx2GenLastGroupTime;
                // Plausible production periods only: a pause, resize
                // or multiplier switch reads as one huge delta and
                // must not poison the estimate.
                if (delta >= 0.004 && delta <= 0.1) {
                    // Phase-tune slice: slower smoothing (was 0.8/0.2).
                    // Successive deltas carry the present-issue jitter
                    // twice over, and a twitchy period estimate moves
                    // every slot boundary with it. Simulation (30 fps
                    // x4 / 60 fps x2, 0.3-2 ms issue jitter) showed the
                    // slower estimate plus the grid snap below cuts
                    // skipped slots by roughly a quarter versus the
                    // old estimate alone, at no cost when production
                    // genuinely changes rate (the snap releases as
                    // soon as the estimate leaves the grid band).
                    _armsx2GenPeriodEstimate = _armsx2GenPeriodEstimate > 0.0
                        ? 0.9 * _armsx2GenPeriodEstimate + 0.1 * delta
                        : delta;
                }
            }
            _armsx2GenLastGroupTime = groupTime;
        }
        const unsigned slots = layerCount + 1;
        double period = _armsx2GenPeriodEstimate;
        if (!(period > 0.0))
            period = slots * interval;
        // Phase-tune slice: grid snap. Production that lands on the
        // refresh grid (60x2, 40x3, 30x4 — including the 59.94/29.97
        // variants, 0.1% off) should divide the grid exactly, not an
        // estimate wobbling around it with issue jitter; within 3%
        // of the grid period, use the grid period. Off-grid
        // production (50 fps x2) keeps the measured estimate.
        const double gridPeriod = slots * interval;
        if (std::fabs(period - gridPeriod) < 0.03 * gridPeriod)
            period = gridPeriod;
        const double age = link.targetTimestamp - groupTime;
        self.armsx2GenToggleTicks++;
        if (layerCount > 0 && groupTime > 0.0 && age >= 0.0 &&
            age <= period + 1.5 * interval) {
            // Within the current production period (the extra
            // 1.5-interval bound also covers a tick that runs just
            // before the next present group is noted; at x2 the
            // bound is step 3z's 3.5 intervals).
            //
            // Phase-tune slice: no fmod wrap. The old decision took
            // fmod(age, period), so a tick landing after the period
            // elapsed but before the next group was noted wrapped
            // back to generated slot 0 — motion stepped backwards
            // (real frame, then the oldest generated frame again),
            // which reads as a catch/judder, and issue-time jitter
            // decided how often it happened (simulation: 36-271
            // backwards steps per 60 s at 30 fps x4 depending on
            // jitter, matching the on-device visible-count spread).
            // Clamping to the last slot instead holds the real
            // frame until the next group arrives: a plain repeat,
            // never a backwards step.
            unsigned slot = static_cast<unsigned>(age / (period / slots));
            if (slot >= slots)
                slot = slots - 1;
            // Monotonic guard: within one production group the shown
            // slot never moves backwards, whatever the estimate or
            // a late atomic read does. (In simulation the clamp
            // alone already prevents backwards steps; this is the
            // belt to its braces for estimate transients.)
            if (groupTime == _armsx2GenShownGroupTime &&
                _armsx2GenShownSlot > static_cast<NSInteger>(slot))
                slot = static_cast<unsigned>(_armsx2GenShownSlot);
            // Repeat/skip diagnostics (dev log only): compare the
            // shown (group, slot) against the previous tick's.
            if (_armsx2GenShownSlot >= 0) {
                if (groupTime == _armsx2GenShownGroupTime) {
                    const NSInteger step = static_cast<NSInteger>(slot) - _armsx2GenShownSlot;
                    if (step == 0)
                        self.armsx2GenToggleRepeatTicks++;
                    else if (step > 1)
                        self.armsx2GenToggleSkipSlots += static_cast<NSUInteger>(step - 1);
                    else if (step < 0)
                        self.armsx2GenToggleBackSteps++;
                } else if (groupTime > _armsx2GenShownGroupTime) {
                    // New group: slots between the previous shown
                    // slot and this one were never shown. (If whole
                    // groups were missed this undercounts; it is an
                    // estimate for the dev log, not an exact audit.)
                    const NSInteger step = (static_cast<NSInteger>(slots) - _armsx2GenShownSlot) +
                                           static_cast<NSInteger>(slot);
                    if (step > 1)
                        self.armsx2GenToggleSkipSlots += static_cast<NSUInteger>(step - 1);
                }
            }
            _armsx2GenShownGroupTime = groupTime;
            _armsx2GenShownSlot = static_cast<NSInteger>(slot);
            if (slot < layerCount) {
                showIndex = static_cast<NSInteger>(slot);
                _armsx2GenToggleVisibleTicks[slot]++;
            }
        } else {
            // No generated present recently: generation declined,
            // paused, resizing or tearing down. Stay hidden so the
            // real frame shows, exactly like the single-chain path.
            // Forget the shown slot so resumption is not counted as
            // a skip/backwards step in the diagnostics.
            self.armsx2GenToggleStaleTicks++;
            _armsx2GenShownSlot = -1;
            _armsx2GenShownGroupTime = 0.0;
        }
        if (self.armsx2GenToggleTicks >= 1200) {
            // Diagnostic only: dev log (Verbose Logging), like the
            // rest of the LSFG periodic diagnostics since slice 4.
            DevCon.WriteLn("[LSFG step3z] gen layer toggle: ticks=%lu multiplier=%u "
                            "visible=%lu/%lu/%lu changes=%lu stale=%lu "
                            "repeat=%lu skip=%lu back=%lu",
                            (unsigned long)self.armsx2GenToggleTicks,
                            layerCount + 1,
                            (unsigned long)_armsx2GenToggleVisibleTicks[0],
                            (unsigned long)_armsx2GenToggleVisibleTicks[1],
                            (unsigned long)_armsx2GenToggleVisibleTicks[2],
                            (unsigned long)self.armsx2GenToggleChanges,
                            (unsigned long)self.armsx2GenToggleStaleTicks,
                            (unsigned long)self.armsx2GenToggleRepeatTicks,
                            (unsigned long)self.armsx2GenToggleSkipSlots,
                            (unsigned long)self.armsx2GenToggleBackSteps);
            self.armsx2GenToggleTicks = 0;
            _armsx2GenToggleVisibleTicks[0] = 0;
            _armsx2GenToggleVisibleTicks[1] = 0;
            _armsx2GenToggleVisibleTicks[2] = 0;
            self.armsx2GenToggleChanges = 0;
            self.armsx2GenToggleStaleTicks = 0;
            self.armsx2GenToggleRepeatTicks = 0;
            self.armsx2GenToggleSkipSlots = 0;
            self.armsx2GenToggleBackSteps = 0;
        }
    } else {
        // Disabled (fallback, shutdown, multiplier switch in flight):
        // forget the measured period so re-enabling starts from the
        // refresh-grid assumption, and fall through to hide every
        // generated layer — including any above a shrunken count.
        _armsx2GenPeriodEstimate = 0.0;
        _armsx2GenLastGroupTime = 0.0;
        _armsx2GenShownSlot = -1;
        _armsx2GenShownGroupTime = 0.0;
    }
    // Exclusive visibility: at most one generated layer shows, the
    // rest stay hidden regardless of z-order. One transaction, and
    // only when something actually flips.
    BOOL needsChange = NO;
    for (NSUInteger i = 0; i < self.armsx2GenViews.count; i++) {
        if (self.armsx2GenViews[i].hidden != (static_cast<NSInteger>(i) != showIndex)) {
            needsChange = YES;
            break;
        }
    }
    if (needsChange) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (NSUInteger i = 0; i < self.armsx2GenViews.count; i++) {
            const BOOL wantHidden = static_cast<NSInteger>(i) != showIndex;
            if (self.armsx2GenViews[i].hidden != wantHidden) {
                self.armsx2GenViews[i].hidden = wantHidden;
                self.armsx2GenToggleChanges++;
            }
        }
        [CATransaction commit];
    }
}
- (CGFloat)armsx2NativeContentScale {
    UIScreen* screen = self.window.screen ?: UIScreen.mainScreen;
    CGFloat scale = screen.nativeScale > 0.0 ? screen.nativeScale : screen.scale;
    return scale > 0.0 ? scale : 1.0;
}
- (void)armsx2ApplyNativeContentScale {
    const CGFloat scale = [self armsx2NativeContentScale];
    self.contentScaleFactor = scale;
    self.layer.contentsScale = scale;
    // Step 3w: the generated-frame layer must match the game layer's
    // scale exactly, or its swap chain geometry would differ from the
    // real frame's and GSLsfg would fall back to the single chain.
    for (ARMSX2GenView *gen in self.armsx2GenViews) {
        gen.contentScaleFactor = scale;
        gen.layer.contentsScale = scale;
    }
}
- (void)layoutSubviews {
    [super layoutSubviews];
    [self armsx2ApplyNativeContentScale];
    if (self.bounds.size.width <= 0.0 || self.bounds.size.height <= 0.0)
        return;

    CGFloat scale = self.contentScaleFactor;
    CAMetalLayer *mtl = (CAMetalLayer *)self.layer;
    mtl.drawableSize = CGSizeMake(self.bounds.size.width * scale,
                                   self.bounds.size.height * scale);
    // Step 3w: keep the generated-frame view glued to the game view —
    // same frame, same drawableSize — so both swap chains always share
    // one geometry (see armsx2ApplyNativeContentScale).
    [self armsx2EnsureGenView];
    for (ARMSX2GenView *gen in self.armsx2GenViews) {
        gen.frame = self.bounds;
        ((CAMetalLayer *)gen.layer).drawableSize = mtl.drawableSize;
    }
    int w = std::max(1, (int)(self.bounds.size.width * scale + 0.5));
    int h = std::max(1, (int)(self.bounds.size.height * scale + 0.5));
    float s = (float)scale;

    // Keep corner-anchored OSD out of the notch, the Dynamic Island and the home indicator, using
    // UIKit's safe area: no flat inset fits both square corners and a cut-out.
    const UIEdgeInsets safe = self.safeAreaInsets;
    ImGuiManager::SetOSDSafeAreaInsets((float)(safe.left * scale), (float)(safe.top * scale),
                                       (float)(safe.right * scale), (float)(safe.bottom * scale));

    // Runs on the main thread, but the MTGS ring's one producer is the CPU thread, so hop through
    // Host::RunOnGSThread. The insets go direct: that hop drops work while the GS thread is closed.
    Host::RunOnGSThread([w, h, s]() {
        GSResizeDisplayWindow(w, h, s);
    });
}
@end
