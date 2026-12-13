#pragma once
#import <UIKit/UIKit.h>

@interface ARMSX2GameView : UIView
/// LSFG N-layer split: the generated-frame view for layer index,
/// layered above this view's own CAMetalLayer. Each is
/// CAMetalLayer-backed like the game view, so it has its own
/// drawable pool; generated frames present into these views (one
/// per generated frame in display order, index 0 first) while real
/// frames keep presenting into the game view. Views are created on
/// demand up to the requested index (max 3, for x4) and stacked in
/// index order. Each starts hidden; the game view's display link
/// unhides exactly one for its refresh slot while frame generation
/// presents through the split chains, and keeps all hidden
/// otherwise. Never takes touches, and tracks the game view's
/// bounds, contentsScale and drawableSize. Returns nil for an
/// out-of-range index. Main thread only.
- (UIView *)armsx2GenViewAtIndex:(NSUInteger)index;
@end
