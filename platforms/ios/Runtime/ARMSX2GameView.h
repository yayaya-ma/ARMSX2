#pragma once
#import <UIKit/UIKit.h>

@interface ARMSX2GameView : UIView
/// LSFG step 3w (two-layer split, slices a+b): the generated-frame view
/// layered above this view's own CAMetalLayer. It is CAMetalLayer-backed
/// like the game view, so it has its own drawable pool; generated frames
/// present into it while real frames keep presenting into the game view.
/// It starts hidden; since step 3z (slice c) the game view's display
/// link unhides it for the generated frame's refresh slot while frame
/// generation presents through the second chain, and keeps it hidden
/// otherwise. It never takes touches, and tracks the game view's bounds,
/// contentsScale and drawableSize. Created with the game view; never nil
/// after init.
- (UIView *)armsx2GenView;
/// N-layer slice 1: the generated-frame view for layer index (0 is
/// the step 3w view above). Views are created on demand up to the
/// requested index and stacked in index order above the game view;
/// only index 0 is requested so far (x2), so no extra view exists
/// until a later slice asks for one. Same guarantees as
/// armsx2GenView: hidden until the display toggle shows it, never
/// takes touches, tracks bounds/contentsScale/drawableSize.
- (UIView *)armsx2GenViewAtIndex:(NSUInteger)index;
@end
