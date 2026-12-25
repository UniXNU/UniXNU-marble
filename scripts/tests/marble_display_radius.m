// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <assert.h>
#include <math.h>
typedef struct { double tl, tr, bl, br; } TestRadii;
typedef CGPoint TestPoint;
typedef CGSize TestSize;
typedef CGRect TestRect;
typedef struct { double top, leading, bottom, trailing; } TestInsets;
@interface UISDisplaySingleRectShape : NSObject
@property(nonatomic) TestRect rect;
- (instancetype)initWithRect:(TestRect)rect;
@end
@implementation UISDisplaySingleRectShape
- (instancetype)initWithRect:(TestRect)rect {
    if ((self = [super init])) _rect = rect;
    return self;
}
@end
@interface TestDisplayConfig : NSObject
@property(nonatomic) BOOL mainDisplay;
@property(nonatomic) TestRect bounds;
@end
@implementation TestDisplayConfig
- (BOOL)isMainDisplay { return _mainDisplay; }
@end
@interface _UIDisplayInfoProvider : NSObject
@property(nonatomic, retain) TestDisplayConfig *displayConfiguration;
@end
@implementation _UIDisplayInfoProvider
- (id)exclusionArea { return [[[UISDisplaySingleRectShape alloc] initWithRect:(TestRect){{134, 11}, {125, 37}}] autorelease]; }
@end
@interface UIScreen : NSObject
@property(nonatomic) BOOL embedded;
@property(nonatomic) double scale;
+ (instancetype)mainScreen;
@end
static UIScreen *gTestMainScreen;
@implementation UIScreen
+ (instancetype)mainScreen { return gTestMainScreen; }
- (BOOL)_isEmbeddedScreen { return _embedded; }
- (double)_displayCornerRadius { return 55; }
- (double)_displayCornerRadiusIgnoringZoom { return 56; }
- (TestRect)_referenceBounds { return (TestRect){{0, 0}, {393, 852}}; }
- (id)_exclusionArea { return [[[UISDisplaySingleRectShape alloc] initWithRect:(TestRect){{134, 11}, {125, 37}}] autorelease]; }
@end
@interface SBFluidSwitcherViewController : NSObject
@end
@implementation SBFluidSwitcherViewController
- (TestRadii)displayCornerRadii { return (TestRadii){55,55,55,55}; }
@end
@interface SBDeviceApplicationSceneViewController : NSObject
@end
@implementation SBDeviceApplicationSceneViewController
- (TestRadii)_displayCornerRadii { return (TestRadii){55,55,55,55}; }
@end
@interface SBSystemApertureSettings : NSObject
@end
@implementation SBSystemApertureSettings
- (BOOL)backgroundBlurEnabled { return YES; }
@end
@interface SBSystemApertureViewController : NSObject
@property(nonatomic) BOOL blurViewConfigured;
@end
@implementation SBSystemApertureViewController
- (void)_configureVariableBlur { self.blurViewConfigured = YES; }
@end
@interface SBUISystemApertureLayoutMetrics : NSObject
@end
@implementation SBUISystemApertureLayoutMetrics
- (TestSize)sensorRegionSize { return (TestSize){125.0, 36.6667}; }
- (double)_minimumScreenEdgeInset { return 11.3333; }
@end
@interface TestStatusBar : NSObject
@property(nonatomic) TestRect bounds;
@property(nonatomic) long orientation;
@end
@implementation TestStatusBar
@end
@interface STUIStatusBarVisualProvider_DynamicSplit : NSObject
@property(nonatomic, retain) TestStatusBar *statusBar;
@end
@implementation STUIStatusBarVisualProvider_DynamicSplit
+ (double)height { return 53.6667; }
- (TestInsets)additionalEdgeInsetAdjustments { return (TestInsets){9, 8, 7, 6}; }
@end
@interface STUIStatusBarVisualProvider_DynamicSplitSmallIsland : STUIStatusBarVisualProvider_DynamicSplit
@end
@implementation STUIStatusBarVisualProvider_DynamicSplitSmallIsland
- (TestInsets)additionalEdgeInsetAdjustments { return (TestInsets){-0.3333, 0, 0, 0.6667}; }
@end
@interface STUIStatusBarVisualProvider_DynamicSplitMediumSmallIsland : STUIStatusBarVisualProvider_DynamicSplit
@end
@implementation STUIStatusBarVisualProvider_DynamicSplitMediumSmallIsland
- (TestInsets)additionalEdgeInsetAdjustments { return (TestInsets){-0.3333, 0, 0, 0.3333}; }
@end
@interface STUIStatusBarVisualProvider_Split : NSObject
@end
@implementation STUIStatusBarVisualProvider_Split
- (long)normalIconSize { return 1; }
- (long)expandedIconSize { return 1; }
@end
@interface DBSDisplayZoomMode : NSObject
@property(nonatomic) unsigned long displayZoomOption;
- (TestSize)size;
@end
@implementation DBSDisplayZoomMode
- (TestSize)size { return (TestSize){960.0, 2079.0}; }
@end
@interface DBSDisplayZoomConfigurationController : NSObject
@property(nonatomic) BOOL setterCalled;
- (NSDictionary *)displayZoomModes;
- (DBSDisplayZoomMode *)currentDisplayZoomMode;
- (void)setDisplayZoomMode:(id)mode withRelaunchURL:(id)url transitionWithScreenshot:(BOOL)transition;
- (void)setDisplayZoomMode:(id)mode withRelaunchURL:(id)url;
@end
@implementation DBSDisplayZoomConfigurationController
- (NSDictionary *)displayZoomModes {
    DBSDisplayZoomMode *std = [[DBSDisplayZoomMode new] autorelease];
    std.displayZoomOption = 0;
    DBSDisplayZoomMode *zoomed = [[DBSDisplayZoomMode new] autorelease];
    zoomed.displayZoomOption = 1;
    return @{@"default": std, @"zoomed": zoomed};
}
- (DBSDisplayZoomMode *)currentDisplayZoomMode { return nil; }
- (void)setDisplayZoomMode:(id)mode withRelaunchURL:(id)url transitionWithScreenshot:(BOOL)transition {
    (void)mode; (void)url; (void)transition; _setterCalled = YES;
}
- (void)setDisplayZoomMode:(id)mode withRelaunchURL:(id)url {
    (void)mode; (void)url; _setterCalled = YES;
}
@end
#define MARBLE_DISPLAY_RADIUS 25.5
#include "MarblePhoneUI.m"
int main(void) {
    @autoreleasepool {
        setprogname("SpringBoard");
        UIScreen *screen = [UIScreen new];
        gTestMainScreen = screen;
        screen.scale = 2.0;
        installedRadii &= 1;
        installDisplayRadii();
        assert([screen _displayCornerRadius] == 55 && [screen _displayCornerRadiusIgnoringZoom] == 56);
        TestRect extHole = [[screen _exclusionArea] rect];
        assert(extHole.origin.x == 134 && extHole.origin.y == 11 && extHole.size.width == 125 && extHole.size.height == 37);
        screen.embedded = YES;
        assert([screen _displayCornerRadius] == 25.5 && [screen _displayCornerRadiusIgnoringZoom] == 25.5);
        double expectedW = 284.0 / 3.0, expectedH = 110.0 / 3.0, expectedX = (393.0 - expectedW) * 0.5;
        TestRect hole = [[screen _exclusionArea] rect];
        assert(fabs(hole.origin.x - expectedX) < 1e-6 && fabs(hole.origin.y - 4.0) < 1e-6);
        assert(fabs(hole.size.width - expectedW) < 1e-6 && fabs(hole.size.height - expectedH) < 1e-6);
        _UIDisplayInfoProvider *info = [_UIDisplayInfoProvider new];
        TestDisplayConfig *cfg = [TestDisplayConfig new];
        cfg.bounds = (TestRect){{0, 0}, {393, 852}};
        info.displayConfiguration = cfg;
        TestRect extInfoHole = [[info exclusionArea] rect];
        assert(extInfoHole.size.width == 125);
        cfg.mainDisplay = YES;
        TestRect infoHole = [[info exclusionArea] rect];
        assert(fabs(infoHole.origin.x - expectedX) < 1e-6 && fabs(infoHole.size.width - expectedW) < 1e-6);
        TestRadii a = [[SBFluidSwitcherViewController new] displayCornerRadii];
        TestRadii b = [[SBDeviceApplicationSceneViewController new] _displayCornerRadii];
        assert(a.tl == 25.5 && a.tr == 25.5 && a.bl == 25.5 && a.br == 25.5);
        assert(!memcmp(&a, &b, sizeof(a)));
        assert(installedRadii == 255);
        assert(installedIconSizes == 3);
        assert(installedDisplayZoom == 15);
        DBSDisplayZoomMode *zm = [DBSDisplayZoomMode new];
        for (unsigned long opt = 0; opt <= 3; ++opt) {
            zm.displayZoomOption = opt;
            TestSize s = [zm size];
            assert(s.width == 786.0 && s.height == 1704.0);
        }
        DBSDisplayZoomConfigurationController *zoomCtrl = [DBSDisplayZoomConfigurationController new];
        assert([[zoomCtrl currentDisplayZoomMode] displayZoomOption] == 0);
        [zoomCtrl setDisplayZoomMode:zm withRelaunchURL:nil transitionWithScreenshot:YES];
        [zoomCtrl setDisplayZoomMode:zm withRelaunchURL:nil];
        assert(!zoomCtrl.setterCalled);
        STUIStatusBarVisualProvider_Split *split = [STUIStatusBarVisualProvider_Split new];
        screen.scale = 2.0;
        assert([split normalIconSize] == 11 && [split expandedIconSize] == 11);
        screen.scale = 3.0;
        assert([split normalIconSize] == 1 && [split expandedIconSize] == 1);
        SBSystemApertureViewController *island = [SBSystemApertureViewController new];
        [island _configureVariableBlur];
        assert(island.blurViewConfigured);
        assert(![[SBSystemApertureSettings new] backgroundBlurEnabled]);
        SBUISystemApertureLayoutMetrics *metrics = [SBUISystemApertureLayoutMetrics new];
        TestSize s = [metrics sensorRegionSize];
        assert(fabs(s.width - expectedW) < 1e-6 && fabs(s.height - expectedH) < 1e-6);
        assert([metrics _minimumScreenEdgeInset] == 4.0);
        puts("PASS: preserve variable blur view and disable backdrop via settings");
        puts("PASS: short island (284x110 px), displayInfo exclusionArea, and iconSize=11 on 2x only");
        puts("PASS: embedded display, external display, switcher and launch radii");
    }
}
