/*
 * AirplaneToggle — micro-tweak injected into SpringBoard.
 *
 * Listens for Darwin notifications:
 *   com.mobproxy.airplane.on     -> enable airplane mode
 *   com.mobproxy.airplane.off    -> disable airplane mode
 *   com.mobproxy.airplane.toggle -> toggle
 *
 * From the CLI: airplane-ctl on|off|toggle
 */

#import <notify.h>
#import <Foundation/Foundation.h>

@interface SBAirplaneModeController : NSObject
+ (instancetype)sharedInstance;
- (BOOL)isInAirplaneMode;
- (void)setInAirplaneMode:(BOOL)enabled;
@end

static void setAirplane(BOOL on) {
    SBAirplaneModeController *c = [%c(SBAirplaneModeController) sharedInstance];
    if (c) {
        [c setInAirplaneMode:on];
        NSLog(@"[AirplaneToggle] airplane mode -> %@", on ? @"ON" : @"OFF");
    } else {
        NSLog(@"[AirplaneToggle] SBAirplaneModeController not found");
    }
}

%ctor {
    int tok1, tok2, tok3;

    notify_register_dispatch("com.mobproxy.airplane.on", &tok1,
        dispatch_get_main_queue(), ^(int t) { setAirplane(YES); });

    notify_register_dispatch("com.mobproxy.airplane.off", &tok2,
        dispatch_get_main_queue(), ^(int t) { setAirplane(NO); });

    notify_register_dispatch("com.mobproxy.airplane.toggle", &tok3,
        dispatch_get_main_queue(), ^(int t) {
            SBAirplaneModeController *c = [%c(SBAirplaneModeController) sharedInstance];
            if (c) setAirplane(![c isInAirplaneMode]);
        });

    NSLog(@"[AirplaneToggle] loaded, listening for notifications");
}
