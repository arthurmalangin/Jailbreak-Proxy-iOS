/*
 * airplane-hid — Toggle airplane mode via HID touch simulation.
 *
 * Opens Control Center (swipe down from top-right on iPhone with Face ID,
 * or swipe up from bottom on iPhone 8/SE), then taps the airplane button.
 *
 * Requires HID entitlements (signed with ldid + entitlements.plist).
 *
 * Usage: airplane-hid toggle
 *
 * Uses the IOKit HID event SPI (same approach as TrollVNC).
 */

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <mach/mach_time.h>
#import <unistd.h>
#import <dlfcn.h>

#pragma mark - IOKit HID SPI

typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef double IOHIDFloat;
typedef uint32_t IOHIDDigitizerEventMask;
typedef uint32_t IOHIDEventField;

#define VF_IOHIDEventFieldBase(type) ((type) << 16)

enum {
    kIOHIDEventTypeNULL      = 0,
    kIOHIDEventTypeDigitizer = 11,
};

enum {
    kIOHIDDigitizerEventRange     = 1 << 0,
    kIOHIDDigitizerEventTouch     = 1 << 1,
    kIOHIDDigitizerEventPosition  = 1 << 2,
    kIOHIDDigitizerEventIdentity  = 1 << 5,
    kIOHIDDigitizerEventAttribute = 1 << 6,
};

#define kIOHIDEventFieldIsBuiltIn  (VF_IOHIDEventFieldBase(kIOHIDEventTypeNULL) + 4)
#define kIOHIDEventFieldDigitizerMajorRadius  (VF_IOHIDEventFieldBase(kIOHIDEventTypeDigitizer) + 20)
#define kIOHIDEventFieldDigitizerMinorRadius  (VF_IOHIDEventFieldBase(kIOHIDEventTypeDigitizer) + 21)
#define kIOHIDEventFieldDigitizerIsDisplayIntegrated (VF_IOHIDEventFieldBase(kIOHIDEventTypeDigitizer) + 25)

#define kGSEventPathInfoInRange (1 << 0)
#define kGSEventPathInfoInTouch (1 << 1)

enum { kIOHIDDigitizerTransducerTypeHand = 3 };

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreate(CFAllocatorRef);
extern void IOHIDEventSystemClientDispatchEvent(IOHIDEventSystemClientRef, IOHIDEventRef);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, IOHIDDigitizerEventMask, uint32_t, IOHIDFloat, IOHIDFloat, IOHIDFloat, IOHIDFloat, IOHIDFloat, Boolean, Boolean, uint32_t);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef, uint64_t, uint32_t, uint32_t, IOHIDDigitizerEventMask, IOHIDFloat, IOHIDFloat, IOHIDFloat, IOHIDFloat, IOHIDFloat, Boolean, Boolean, uint32_t);
extern void IOHIDEventAppendEvent(IOHIDEventRef, IOHIDEventRef, uint32_t);
extern void IOHIDEventSetSenderID(IOHIDEventRef, uint64_t);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef, IOHIDEventField, int);
extern void IOHIDEventSetFloatValue(IOHIDEventRef, IOHIDEventField, IOHIDFloat);

static IOHIDEventSystemClientRef g_client = NULL;
static IOHIDFloat g_pathMajorRadius = 0;
static UInt8 g_pathProximity = 0;

typedef enum { PhaseDown, PhaseMove, PhaseUp } GPhase;

static void dispatchPhase(GPhase phase, double xf, double yf) {
    if (!g_client) return;
    if (xf < 0) xf = 0; if (xf > 1) xf = 1;
    if (yf < 0) yf = 0; if (yf > 1) yf = 1;

    IOHIDDigitizerEventMask mask = kIOHIDDigitizerEventTouch;
    if (phase == PhaseMove) {
        mask = kIOHIDDigitizerEventPosition | kIOHIDDigitizerEventAttribute;
    } else {
        mask |= kIOHIDDigitizerEventIdentity;
    }
    BOOL touching = (phase != PhaseUp);
    if (phase == PhaseDown) {
        g_pathMajorRadius = 5.0;
        g_pathProximity = kGSEventPathInfoInTouch | kGSEventPathInfoInRange;
    } else if (phase == PhaseUp) {
        g_pathMajorRadius = 0;
        g_pathProximity = 0;
    }
    uint64_t ts = mach_absolute_time();
    IOHIDEventRef parent = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, ts, kIOHIDDigitizerTransducerTypeHand, 0, 0, mask, 0, 0, 0, 0, 0, 0, NO, touching, 0);
    if (!parent) return;
    IOHIDEventSetIntegerValue(parent, kIOHIDEventFieldIsBuiltIn, 1);
    IOHIDEventSetIntegerValue(parent, kIOHIDEventFieldDigitizerIsDisplayIntegrated, 1);
    BOOL cRange = (g_pathProximity & kGSEventPathInfoInRange) != 0;
    BOOL cTouch = (g_pathProximity & kGSEventPathInfoInTouch) != 0;
    IOHIDEventRef child = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, ts, 2, 2, mask, xf, yf, 0, 0, 90.0, cRange, cTouch, 0);
    if (!child) { CFRelease(parent); return; }
    IOHIDEventSetFloatValue(child, kIOHIDEventFieldDigitizerMinorRadius, g_pathMajorRadius);
    IOHIDEventSetFloatValue(child, kIOHIDEventFieldDigitizerMajorRadius, g_pathMajorRadius);
    IOHIDEventAppendEvent(parent, child, 0);
    IOHIDEventSetSenderID(parent, 0x8000000817319371ULL);
    IOHIDEventSystemClientDispatchEvent(g_client, parent);
    CFRelease(child);
    CFRelease(parent);
}

static void tap(double x, double y, uint32_t ms) {
    dispatchPhase(PhaseDown, x, y);
    usleep(ms * 1000);
    dispatchPhase(PhaseUp, x, y);
}

static void swipe(double x1, double y1, double x2, double y2, uint32_t ms) {
    int steps = ms / 16;
    if (steps < 3) steps = 3;
    dispatchPhase(PhaseDown, x1, y1);
    for (int i = 1; i <= steps; i++) {
        double t = (double)i / (double)steps;
        dispatchPhase(PhaseMove, x1 + (x2-x1)*t, y1 + (y2-y1)*t);
        usleep(16000);
    }
    dispatchPhase(PhaseUp, x2, y2);
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        g_client = IOHIDEventSystemClientCreate(kCFAllocatorDefault);
        if (!g_client) {
            fprintf(stderr, "Failed to create HID client (entitlements missing?)\n");
            return 1;
        }

        /* iPhone 8 = home button device. Control Center = swipe UP from bottom. */
        /* Airplane button is in the top-left area of CC. */

        fprintf(stderr, "Opening Control Center (swipe up from bottom)...\n");
        swipe(0.5, 0.99, 0.5, 0.4, 300);
        usleep(800000); /* wait for CC animation */

        /* Airplane mode button position in CC grid.
         * CC layout on iPhone 8 (iOS 16):
         *   Row 1: Airplane | Cellular | WiFi | Bluetooth
         *   The 4 buttons are in a 2x2 grid in the top-left corner of CC.
         *   Airplane = top-left of the grid ≈ normalized (0.20, 0.18) */
        fprintf(stderr, "Tapping airplane button...\n");
        tap(0.20, 0.18, 100);
        usleep(500000);

        /* Close CC */
        fprintf(stderr, "Closing Control Center...\n");
        tap(0.5, 0.95, 50);

        fprintf(stderr, "Done.\n");
        return 0;
    }
}
