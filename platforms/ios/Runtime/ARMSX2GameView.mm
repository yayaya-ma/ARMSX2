// ARMSX2GameView.mm — the game render view and its Metal layer
// SPDX-License-Identifier: GPL-3.0+

#import <UIKit/UIKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>

#include "pcsx2/Host.h"
#include "pcsx2/GS/GS.h"
#include "pcsx2/ImGui/ImGuiManager.h"

#import "ARMSX2GameView.h"

@interface ARMSX2GameView ()
@property (nonatomic, strong) CADisplayLink *armsx2FrameRateLink;
@end

#pragma mark - ARMSX2GameView
@implementation ARMSX2GameView
+ (Class)layerClass { return [CAMetalLayer class]; }
- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        // LSFG step 3v experiment: presentsWithTransaction=YES. With the
        // default (NO), drawable presents go straight to the compositor and
        // the measured release latency (~37.5 ms across a 3-drawable pool)
        // caps LSFG at ~80 presents/s (25 ms production period) no matter
        // how submission is restructured. Transaction-synchronized presents
        // take a different compositor path and may release drawables on a
        // different schedule. Risk: presents only take effect at the next
        // CATransaction commit, so if commits are not driven regularly the
        // display could stall or lag; the experiment is judged on device
        // (frames/period and whether the picture moves at all) and reverted
        // if it stalls. Re-asserted and logged in
        // CocoaTools::CreateMetalLayer in case MoltenVK overwrites it.
        ((CAMetalLayer*)self.layer).presentsWithTransaction = YES;
        [self armsx2ApplyNativeContentScale];
    }
    return self;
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
