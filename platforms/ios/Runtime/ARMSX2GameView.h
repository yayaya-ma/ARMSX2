#pragma once
#import <UIKit/UIKit.h>

@interface ARMSX2GameView : UIView
/// LSFG step 3w (two-layer split, slices a+b): the generated-frame view
/// layered above this view's own CAMetalLayer. It is CAMetalLayer-backed
/// like the game view, so it has its own drawable pool; generated frames
/// present into it while real frames keep presenting into the game view.
/// It starts hidden and stays hidden through slice b (the display toggle
/// is slice c), never takes touches, and tracks the game view's bounds,
/// contentsScale and drawableSize. Created with the game view; never nil
/// after init.
- (UIView *)armsx2GenView;
@end
