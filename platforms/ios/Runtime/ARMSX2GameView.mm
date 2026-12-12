// ARMSX2GameView.mm — the game render view and its Metal layer
// SPDX-License-Identifier: GPL-3.0+

#import <UIKit/UIKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>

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
// real frames only. The hidden toggle that alternates the two layers on
// screen is slice c.
@interface ARMSX2GenView : UIView
@end

@implementation ARMSX2GenView
+ (Class)layerClass { return [CAMetalLayer class]; }
@end

@interface ARMSX2GameView ()
@property (nonatomic, strong) CADisplayLink *armsx2FrameRateLink;
@property (nonatomic, strong) ARMSX2GenView *armsx2GenViewStorage;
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
    [self armsx2EnsureGenView];
    return self.armsx2GenViewStorage;
}
- (void)armsx2EnsureGenView {
    if (self.armsx2GenViewStorage)
        return;
    ARMSX2GenView *gen = [[ARMSX2GenView alloc] initWithFrame:self.bounds];
    gen.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    gen.userInteractionEnabled = NO;
    gen.opaque = YES;
    gen.backgroundColor = [UIColor blackColor];
    gen.hidden = YES;
    [self addSubview:gen];
    self.armsx2GenViewStorage = gen;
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
    if (self.armsx2GenViewStorage) {
        self.armsx2GenViewStorage.contentScaleFactor = scale;
        self.armsx2GenViewStorage.layer.contentsScale = scale;
        ((CAMetalLayer*)self.armsx2GenViewStorage.layer).contentsScale = scale;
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
    self.armsx2GenViewStorage.frame = self.bounds;
    ((CAMetalLayer *)self.armsx2GenViewStorage.layer).drawableSize = mtl.drawableSize;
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
