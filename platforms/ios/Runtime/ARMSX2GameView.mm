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
// its worst failure is a visual repeat or skip, not a stall.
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
// N-layer slice 1: the toggle state is sized for the maximum
// generated-layer count (multiplier cap 4, so 3 generated layers),
// but only layer 0 is ever enabled or noted so far — the tick below
// still runs the step 3z two-slot phase decision against layer 0,
// so x2 display behaviour is unchanged. The count is recorded for
// the later slice that generalises the phase decision to N slots.
constexpr unsigned kMaxGenLayers = 3;
std::atomic<bool> s_gen_toggle_enabled{false};
std::atomic<unsigned> s_gen_toggle_layer_count{0};
std::atomic<double> s_last_gen_present_time[kMaxGenLayers]{}; // CACurrentMediaTime base
} // namespace

namespace CocoaTools {
void SetGenLayerDisplayToggleEnabled(bool enabled, unsigned gen_layer_count) {
    s_gen_toggle_enabled.store(enabled, std::memory_order_relaxed);
    s_gen_toggle_layer_count.store(enabled ? gen_layer_count : 0, std::memory_order_relaxed);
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

@interface ARMSX2GameView ()
@property (nonatomic, strong) CADisplayLink *armsx2FrameRateLink;
// N-layer slice 1: generated views by layer index, created on
// demand up to the highest index requested. Only index 0 exists
// until a later slice requests more (x3/x4).
@property (nonatomic, strong) NSMutableArray<ARMSX2GenView *> *armsx2GenViews;
// Step 3z toggle counters (main thread only), logged and reset every
// ~1200 enabled ticks so the session log shows the toggle actually
// alternating at refresh cadence without flooding it.
@property (nonatomic) NSUInteger armsx2GenToggleTicks;
@property (nonatomic) NSUInteger armsx2GenToggleVisibleTicks;
@property (nonatomic) NSUInteger armsx2GenToggleChanges;
@property (nonatomic) NSUInteger armsx2GenToggleStaleTicks;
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
        [self armsx2ApplyNativeContentScale];
        [self armsx2EnsureGenView];
    }
    return self;
}
- (UIView *)armsx2GenView {
    return [self armsx2GenViewAtIndex:0];
}
- (UIView *)armsx2GenViewAtIndex:(NSUInteger)index {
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
// host's plist, so the request has to happen in-process as well. The tick
// does no work; the link's frame rate range is the whole point.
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
        self.armsx2FrameRateLink.paused = YES;
    }
}
- (void)armsx2FrameRateLinkTick:(CADisplayLink *)link {
    // LSFG step 3z (slice c): alternate the generated layer on screen.
    // The link is pinned to 120 Hz, so each tick decides visibility for
    // the frame displayed at link.targetTimestamp. Generated and real
    // presents are issued back to back once per produced frame (no
    // pacing since step 3y — its 125/s issue cap was the period
    // floor), so the phase reference is the last generated present's
    // issue time: the generated frame owns the first refresh slot after
    // its present, the real frame the next, and production at 60 fps
    // makes the pattern repeat every two refreshes. No pacing is
    // reintroduced: the toggle only reads timestamps, it never holds a
    // present back, so the issue rate — and with it production — is
    // exactly what step 3y measured. Phase drift or a late drawable
    // shows up as one repeated or skipped generated frame, nothing
    // worse; the gate never waits on this.
    // N-layer slice 1: only layer 0 exists and only its toggle runs
    // (step 3z logic unchanged). Later slices generalise this tick
    // to pick the visible layer by slot; until then layers above 0
    // are never created, let alone shown.
    ARMSX2GenView *gen = self.armsx2GenViews.firstObject;
    if (!gen)
        return;
    BOOL visible = NO;
    if (s_gen_toggle_enabled.load(std::memory_order_relaxed)) {
        const double gen_time = s_last_gen_present_time[0].load(std::memory_order_relaxed);
        double interval = link.targetTimestamp - link.timestamp;
        if (!(interval > 0.0) || interval > 0.05)
            interval = 1.0 / 120.0;
        const double age = link.targetTimestamp - gen_time;
        self.armsx2GenToggleTicks++;
        if (gen_time > 0.0 && age >= 0.0 && age <= 3.5 * interval) {
            // Within the current pair of slots (the 3.5-interval bound
            // also covers a tick that runs just before the next
            // generated present is noted: age then reads one pair
            // older and the phase is unchanged). First slot of the
            // pair shows the generated frame, second the real one.
            visible = std::fmod(age, 2.0 * interval) < interval;
            if (visible)
                self.armsx2GenToggleVisibleTicks++;
        } else {
            // No generated present recently: generation declined,
            // paused, resizing or tearing down. Stay hidden so the
            // real frame shows, exactly like the single-chain path.
            self.armsx2GenToggleStaleTicks++;
        }
        if (self.armsx2GenToggleTicks >= 1200) {
            Console.WriteLn("[LSFG step3z] gen layer toggle: ticks=%lu visible=%lu changes=%lu stale=%lu",
                            (unsigned long)self.armsx2GenToggleTicks,
                            (unsigned long)self.armsx2GenToggleVisibleTicks,
                            (unsigned long)self.armsx2GenToggleChanges,
                            (unsigned long)self.armsx2GenToggleStaleTicks);
            self.armsx2GenToggleTicks = 0;
            self.armsx2GenToggleVisibleTicks = 0;
            self.armsx2GenToggleChanges = 0;
            self.armsx2GenToggleStaleTicks = 0;
        }
    }
    if (gen.hidden == visible) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        gen.hidden = !visible;
        [CATransaction commit];
        self.armsx2GenToggleChanges++;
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
    ((CAMetalLayer*)self.layer).contentsScale = scale;
    // Step 3w: the generated-frame layer must match the game layer's
    // scale exactly, or its swap chain geometry would differ from the
    // real frame's and GSLsfg would fall back to the single chain.
    for (ARMSX2GenView *gen in self.armsx2GenViews) {
        gen.contentScaleFactor = scale;
        gen.layer.contentsScale = scale;
        ((CAMetalLayer*)gen.layer).contentsScale = scale;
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
