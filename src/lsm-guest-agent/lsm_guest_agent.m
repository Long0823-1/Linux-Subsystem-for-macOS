// LSM Guest Integration Agent (macOS x86_64 / arm64)
// Connects to Windows host lsmd.exe over virtio-net/vsock TCP bridge (port 4445).
// Discovers genuine macOS application windows via CoreGraphics / AppKit,
// streams per-window surfaces to LSM DirectComposition compositor,
// injects host keyboard/mouse/scroll events via CGEventPost,
// syncs NSPasteboard <-> Windows Clipboard, and launches .app bundles
// (routing ARM64-only binaries through rebar/maclator when on x86_64 guest).

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#if __has_include(<ScreenCaptureKit/ScreenCaptureKit.h>)
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#define LSM_HAVE_SCK 1
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>
#include <zlib.h>

#define LSM_MAGIC 0x57534D31u
#define LSM_PROTO_VERSION 1u
#define LSM_AGENT_VERSION "0.2.9"

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t channel;
    uint16_t type;
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_size;
} LsmFrameHeader;

typedef struct {
    uint64_t window_id;
    uint64_t parent_window_id;
    uint32_t pid;
    uint32_t style_flags;
    int32_t x, y, width, height;
    float scale_factor;
    uint8_t visible;
    uint8_t focused;
    uint16_t title_len;
} LsmWindowDescriptor;

typedef struct {
    uint64_t window_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixel_format; // 0 = BGRA8888
    uint32_t dirty_x, dirty_y, dirty_w, dirty_h;
    uint64_t iosurface_id;
    uint64_t timestamp_us;
} LsmWindowFrameHeader;

typedef struct {
    uint64_t window_id;
    uint32_t vk_code;
    uint32_t mac_keycode;
    uint32_t modifiers;
    uint8_t pressed;
    uint8_t repeat;
    uint16_t reserved;
} LsmInputKeyEvent;

typedef struct {
    uint64_t window_id;
    int32_t x, y;
    uint32_t modifiers;
} LsmInputMouseMoveEvent;

typedef struct {
    uint64_t window_id;
    int32_t x, y;
    uint8_t button;
    uint8_t pressed;
    uint16_t clicks;
    uint32_t modifiers;
} LsmInputMouseButtonEvent;

typedef struct {
    uint64_t window_id;
    int32_t x, y;
    float delta_x, delta_y;
    uint32_t modifiers;
} LsmInputScrollEvent;

typedef struct {
    uint64_t window_id;
    uint32_t action; // 1 move, 2 resize, 3 focus, 4 minimize, 5 maximize, 6 restore, 7 close
    int32_t arg1, arg2, arg3, arg4;
} LsmWindowActionEvent;
#pragma pack(pop)

static NSMutableDictionary<NSNumber *, NSValue *> *g_window_bounds = nil;
static NSMutableDictionary<NSNumber *, NSNumber *> *g_window_pids = nil;
static NSMutableSet<NSNumber *> *g_known_windows = nil;
// Host-requested capture density (frame pixels per macOS point), set from
// the host monitor scale. 1 = nominal capture; >1 uses ScreenCaptureKit
// scaled capture (public API, existing Screen Recording grant) instead
// of CGWindowListCreateImage BestResolution, which triggers Tahoe's
// private-window-picker prompt. True sharpness above 1x also needs a
// HiDPI guest display mode; on a 1x guest display WindowServer upscales.
static float g_capture_density = 1.0f;

static uint32_t g_seq = 1;

static BOOL send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return NO;
        p += n;
        len -= (size_t)n;
    }
    return YES;
}

static BOOL send_frame(int fd, uint16_t channel, uint16_t type, const void *payload, uint32_t size) {
    LsmFrameHeader hdr = {
        .magic = LSM_MAGIC,
        .version = LSM_PROTO_VERSION,
        .channel = channel,
        .type = type,
        .flags = 0,
        .seq = g_seq++,
        .payload_size = size
    };
    if (!send_all(fd, &hdr, sizeof(hdr))) return NO;
    if (size > 0 && payload) {
        return send_all(fd, payload, size);
    }
    return YES;
}

static void inject_key_event(const LsmInputKeyEvent *ev) {
    if (ev->mac_keycode == 0xFF) return;
    CGEventRef keyEv = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)ev->mac_keycode, ev->pressed != 0);
    if (!keyEv) return;
    CGEventFlags flags = 0;
    if (ev->modifiers & (1u << 0)) flags |= kCGEventFlagMaskShift;
    if (ev->modifiers & (1u << 1)) flags |= kCGEventFlagMaskControl;
    if (ev->modifiers & (1u << 2)) flags |= kCGEventFlagMaskAlternate;
    if (ev->modifiers & (1u << 3)) flags |= kCGEventFlagMaskCommand;
    CGEventSetFlags(keyEv, flags);
    CGEventPost(kCGHIDEventTap, keyEv);
    CFRelease(keyEv);
}

static void inject_mouse_button(const LsmInputMouseButtonEvent *ev) {
    CGPoint pt = CGPointMake(ev->x, ev->y);
    CGEventType type = kCGEventLeftMouseDown;
    CGMouseButton btn = kCGMouseButtonLeft;
    if (ev->button == 0) {
        type = ev->pressed ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
        btn = kCGMouseButtonLeft;
    } else if (ev->button == 1) {
        type = ev->pressed ? kCGEventRightMouseDown : kCGEventRightMouseUp;
        btn = kCGMouseButtonRight;
    } else {
        type = ev->pressed ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        btn = kCGMouseButtonCenter;
    }
    CGEventRef mEv = CGEventCreateMouseEvent(NULL, type, pt, btn);
    if (mEv) {
        CGEventSetIntegerValueField(mEv, kCGMouseEventClickState,
                                    ev->clicks ? ev->clicks : 1);
        CGEventFlags flags = 0;
        if (ev->modifiers & (1u << 0)) flags |= kCGEventFlagMaskShift;
        if (ev->modifiers & (1u << 1)) flags |= kCGEventFlagMaskControl;
        if (ev->modifiers & (1u << 2)) flags |= kCGEventFlagMaskAlternate;
        if (ev->modifiers & (1u << 3)) flags |= kCGEventFlagMaskCommand;
        CGEventSetFlags(mEv, flags);
        CGEventPost(kCGHIDEventTap, mEv);
        CFRelease(mEv);
    }
}

static void post_mouse(CGEventType type, CGPoint pt, CGMouseButton btn) {
    CGEventRef ev = CGEventCreateMouseEvent(NULL, type, pt, btn);
    if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
}

static void inject_mouse_move(const LsmInputMouseMoveEvent *ev) {
    post_mouse(kCGEventMouseMoved, CGPointMake(ev->x, ev->y), kCGMouseButtonLeft);
}

static void inject_scroll(const LsmInputScrollEvent *ev) {
    // Pixel units with fractional accumulation: line units truncated
    // touchpad-sized deltas (<1 line) to zero, so scrolling felt dead.
    static float acc_x = 0, acc_y = 0;
    acc_x += ev->delta_x * 32.0f; acc_y += ev->delta_y * 32.0f;
    int32_t dy = (int32_t)acc_y, dx = (int32_t)acc_x;
    acc_y -= dy; acc_x -= dx;
    if (!dx && !dy) return;
    CGEventRef scroll = CGEventCreateScrollWheelEvent(
        NULL, kCGScrollEventUnitPixel, 2, dy, dx);
    if (!scroll) return;
    CGEventSetLocation(scroll, CGPointMake(ev->x, ev->y));
    CGEventPost(kCGHIDEventTap, scroll);
    CFRelease(scroll);
}

// Press a window's traffic-light button through Accessibility. Clicking
// guessed coordinates misses on apps whose title bar insets the buttons
// differently (measured: TextEdit +15,+15 vs Calculator +25,+25).
static BOOL ax_press_window_button(uint64_t wid, NSRect r, CFStringRef attr) {
    NSNumber *pidNum = g_window_pids[@(wid)];
    if (!pidNum) return NO;
    AXUIElementRef app = AXUIElementCreateApplication((pid_t)pidNum.intValue);
    if (!app) return NO;
    CFTypeRef winsRef = NULL;
    BOOL done = NO;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &winsRef) == kAXErrorSuccess && winsRef) {
        NSArray *wins = (__bridge NSArray *)winsRef;
        for (id wObj in wins) {
            AXUIElementRef win = (__bridge AXUIElementRef)wObj;
            CFTypeRef posRef = NULL;
            CGPoint pos = CGPointZero;
            if (AXUIElementCopyAttributeValue(win, kAXPositionAttribute, &posRef) == kAXErrorSuccess && posRef) {
                AXValueGetValue((AXValueRef)posRef, kAXValueCGPointType, &pos);
                CFRelease(posRef);
            }
            if (fabs(pos.x - r.origin.x) > 4 || fabs(pos.y - r.origin.y) > 4) continue;
            CFTypeRef btnRef = NULL;
            if (AXUIElementCopyAttributeValue(win, attr, &btnRef) == kAXErrorSuccess && btnRef) {
                done = AXUIElementPerformAction((AXUIElementRef)btnRef, kAXPressAction) == kAXErrorSuccess;
                CFRelease(btnRef);
            }
            break;
        }
        CFRelease(winsRef);
    }
    CFRelease(app);
    return done;
}

static void inject_window_action(const LsmWindowActionEvent *ev) {
    NSValue *value = g_window_bounds[@(ev->window_id)];
    if (!value) return;
    NSRect r = value.rectValue;
    if (ev->action == 3) { // focus: click the title bar
        CGPoint pt = CGPointMake(NSMidX(r), r.origin.y + 12);
        post_mouse(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
        post_mouse(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
    } else if (ev->action == 7) { // close
        if (!ax_press_window_button(ev->window_id, r, kAXCloseButtonAttribute)) {
            CGPoint pt = CGPointMake(r.origin.x + 16, r.origin.y + 16);
            post_mouse(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
            post_mouse(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
        }
    } else if (ev->action == 4) { // minimize
        if (!ax_press_window_button(ev->window_id, r, kAXMinimizeButtonAttribute)) {
            CGPoint pt = CGPointMake(r.origin.x + 36, r.origin.y + 16);
            post_mouse(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
            post_mouse(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
        }
    } else if (ev->action == 5 || ev->action == 6) { // maximize/restore
        if (!ax_press_window_button(ev->window_id, r, kAXZoomButtonAttribute)) {
            CGPoint pt = CGPointMake(r.origin.x + 56, r.origin.y + 16);
            post_mouse(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
            post_mouse(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
        }
    } else if (ev->action == 1) { // move: drag the title bar to (arg1, arg2)
        CGPoint from = CGPointMake(NSMidX(r), r.origin.y + 12);
        CGPoint to = CGPointMake(from.x + (ev->arg1 - r.origin.x),
                                 from.y + (ev->arg2 - r.origin.y));
        post_mouse(kCGEventLeftMouseDown, from, kCGMouseButtonLeft);
        for (int i = 1; i <= 8; i++) {
            CGPoint pt = CGPointMake(from.x + (to.x - from.x) * i / 8.0,
                                     from.y + (to.y - from.y) * i / 8.0);
            post_mouse(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft);
            usleep(12000);
        }
        post_mouse(kCGEventLeftMouseUp, to, kCGMouseButtonLeft);
    } else if (ev->action == 2 && ev->arg1 >= 120 && ev->arg2 >= 80) { // resize
        CGPoint from = CGPointMake(NSMaxX(r) - 2, NSMaxY(r) - 2);
        CGPoint to = CGPointMake(r.origin.x + ev->arg1 - 2, r.origin.y + ev->arg2 - 2);
        post_mouse(kCGEventLeftMouseDown, from, kCGMouseButtonLeft);
        for (int i = 1; i <= 8; i++) {
            CGPoint pt = CGPointMake(from.x + (to.x - from.x) * i / 8.0,
                                     from.y + (to.y - from.y) * i / 8.0);
            post_mouse(kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft);
            usleep(12000);
        }
        post_mouse(kCGEventLeftMouseUp, to, kCGMouseButtonLeft);
    }
}

#if LSM_HAVE_SCK
// ScreenCaptureKit scaled window capture at the host-requested density.
// Returns NULL when unavailable/slow; caller falls back to nominal CG
// capture. Shareable-content is cached briefly (enumeration is costly).
static CGImageRef sck_capture_window(uint64_t wid, CGRect rect, float density) {
    if (@available(macOS 14.0, *)) {
        static SCShareableContent *cached = nil;
        static NSDate *cachedAt = nil;
        // Captures run in parallel now; serialize cache refresh only.
        @synchronized ([SCShareableContent class]) {
        if (!cached || [cachedAt timeIntervalSinceNow] < -2.0) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block SCShareableContent *content = nil;
            [SCShareableContent getShareableContentWithCompletionHandler:
                ^(SCShareableContent *c, NSError *e) { content = c; dispatch_semaphore_signal(sem); }];
            if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)) != 0)
                return NULL;
            if (!content) return NULL;
            cached = content; cachedAt = [NSDate date];
        }
        }
        SCWindow *target = nil;
        for (SCWindow *w in cached.windows)
            if (w.windowID == wid) { target = w; break; }
        if (!target) { cached = nil; return NULL; }
        SCContentFilter *filter =
            [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = (size_t)MAX(1, lround(rect.size.width * density));
        cfg.height = (size_t)MAX(1, lround(rect.size.height * density));
        cfg.showsCursor = NO;
        cfg.scalesToFit = YES;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block CGImageRef img = NULL;
        [SCScreenshotManager captureImageWithFilter:filter configuration:cfg
            completionHandler:^(CGImageRef image, NSError *error) {
                if (image) img = CGImageRetain(image);
                dispatch_semaphore_signal(sem);
            }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) != 0) {
            // Timed out: a late completion may still retain into img;
            // leak-check is acceptable vs blocking input, but avoid UAF
            // by not touching img here.
            return NULL;
        }
        return img;
    }
    return NULL;
}
#endif

#if LSM_HAVE_SCK
// Continuous SCStream capture for the focused window: screenshot polling
// costs ~180 ms/frame in this VM (~5 fps, visibly choppy), while a stream
// delivers composited frames at display rate. Latest frame wins; the
// sync loop sends it when dirty. Unfocused windows keep polling.
@interface LsmWindowStream : NSObject <SCStreamOutput, SCStreamDelegate>
@property (nonatomic) uint64_t wid;
@property (nonatomic) float density;
@property (nonatomic) CGSize size;
@property (nonatomic, strong) SCStream *stream;
@property (nonatomic, strong) NSData *latestFrame;
@property (nonatomic) uint32_t frameW;
@property (nonatomic) uint32_t frameH;
@property (nonatomic) BOOL dirty;
@property (nonatomic) BOOL failed;
@property (nonatomic) uint64_t frameCount;
@property (nonatomic, strong) NSDate *startedAt;
@end
@implementation LsmWindowStream
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb
        ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    size_t srcStride = CVPixelBufferGetBytesPerRow(pb);
    const uint8_t *src = CVPixelBufferGetBaseAddress(pb);
    if (src && w > 0 && h > 0) {
        uint32_t stride = (uint32_t)w * 4;
        NSMutableData *data = [NSMutableData dataWithLength:(size_t)stride * h];
        uint8_t *dst = (uint8_t *)data.mutableBytes;
        for (size_t y = 0; y < h; y++)
            memcpy(dst + y * stride, src + y * srcStride, stride);
        @synchronized (self) {
            self.latestFrame = data; self.frameW = (uint32_t)w;
            self.frameH = (uint32_t)h; self.dirty = YES; self.frameCount++;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    NSLog(@"[lsm-guest-agent] display stream stopped error=%@", error);
    self.failed = YES;
}
@end
static LsmWindowStream *g_focus_stream = nil;
static NSDate *g_stream_last_fail = nil;
static void ensure_focus_stream(uint64_t wid, CGRect rect, float density) {
    (void)wid; (void)rect;
    if (@available(macOS 14.0, *)) {
        // One display stream feeds every window by cropping; per-window
        // streams delivered no frames on this guest, and screenshot
        // polling costs ~180 ms/frame.
        if (g_focus_stream && fabsf(g_focus_stream.density - density) < 0.01f &&
            !g_focus_stream.failed)
            return;
        if (g_stream_last_fail && [g_stream_last_fail timeIntervalSinceNow] > -60.0 &&
            (!g_focus_stream || g_focus_stream.failed))
            return; // back off after a dead stream; polling meanwhile
        if (g_focus_stream.stream)
            [g_focus_stream.stream stopCaptureWithCompletionHandler:nil];
        g_focus_stream = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block SCShareableContent *content = nil;
        [SCShareableContent getShareableContentWithCompletionHandler:
            ^(SCShareableContent *c, NSError *e) { content = c; dispatch_semaphore_signal(sem); }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)) != 0)
            return;
        SCDisplay *display = content.displays.firstObject;
        if (!display) return;
        LsmWindowStream *ws = [LsmWindowStream new];
        ws.wid = 0; ws.density = density;
        ws.size = CGSizeMake(display.width, display.height);
        SCContentFilter *filter = [[SCContentFilter alloc]
            initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = (size_t)MAX(1, lround(display.width * density));
        cfg.height = (size_t)MAX(1, lround(display.height * density));
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.showsCursor = NO;
        cfg.scalesToFit = YES;
        cfg.minimumFrameInterval = CMTimeMake(1, 60);
        cfg.queueDepth = 3;
        SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                              configuration:cfg delegate:ws];
        NSError *err = nil;
        if (![stream addStreamOutput:ws type:SCStreamOutputTypeScreen
                  sampleHandlerQueue:dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0)
                               error:&err])
            return;
        ws.stream = stream; ws.startedAt = [NSDate date];
        g_focus_stream = ws;
        [stream startCaptureWithCompletionHandler:^(NSError *e) {
            NSLog(@"[lsm-guest-agent] display stream start error=%@", e);
            if (e) { ws.failed = YES; g_stream_last_fail = [NSDate date]; }
        }];
    }
}
#endif

static void sync_visible_windows(int fd) {
    static NSDate *lastSync = nil;
    static double tickMsAccum = 0; static int tickCount = 0;
    NSDate *syncStart = [NSDate date];
    if (lastSync) {
        tickMsAccum += [syncStart timeIntervalSinceDate:lastSync] * 1000;
        if (++tickCount >= 300) {
            NSLog(@"[lsm-guest-agent] sync tick avg %.1f ms", tickMsAccum / tickCount);
            tickMsAccum = 0; tickCount = 0;
        }
    }
    lastSync = syncStart;
    CFArrayRef list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID
    );
    if (!list) return;
    if (!g_known_windows) g_known_windows = [NSMutableSet set];
    NSMutableSet<NSNumber *> *current = [NSMutableSet set];
    // CGWindowList is front-to-back; its first normal window is the
    // focused one. (NSWorkspace frontmostApplication is stale in this
    // agent: it has no NSApplication run loop to track activations.)
    BOOL focusAssigned = NO;
    // Capture queue: descriptors go out first, then windows are captured
    // in parallel (serial SCK capture of 3 windows ran at ~2 fps).
    NSMutableArray<NSDictionary *> *captureQueue = [NSMutableArray array];
    static uint64_t syncTick = 0;
    syncTick++;
    uint64_t focusedWid = 0;
    CGRect focusedRect = CGRectZero;

    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
        NSNumber *layer = info[(id)kCGWindowLayer];
        int layerValue = layer ? layer.intValue : 0;
        // Normal windows plus the transient surfaces apps open from
        // Finder and elsewhere: floating panels (3), modal dialogs (8),
        // status/popover windows (25) and context menus (101). Each
        // becomes its own rootless host window so right-click menus,
        // sheets and popovers are visible and clickable. Desktop
        // elements, the Dock, menu bar and notification layers stay out.
        if (!(layerValue == 0 || layerValue == 3 || layerValue == 8 ||
              layerValue == 25 || layerValue == 101)) continue;

        NSString *owner = info[(id)kCGWindowOwnerName] ?: @"";
        if ([owner isEqualToString:@"Window Server"] ||
            [owner isEqualToString:@"Dock"] ||
            [owner isEqualToString:@"Control Center"] ||
            [owner isEqualToString:@"Notification Center"] ||
            [owner isEqualToString:@"lsm-guest-agent"]) continue;

        uint64_t wid = [info[(id)kCGWindowNumber] unsignedLongLongValue];
        uint32_t pid = [info[(id)kCGWindowOwnerPID] unsignedIntValue];
        NSString *name = info[(id)kCGWindowName] ?: owner;
        NSDictionary *boundsDict = info[(id)kCGWindowBounds];
        CGRect rect = CGRectZero;
        if (boundsDict) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &rect);
        if (rect.size.width < 16 || rect.size.height < 16) continue;
        // Menu-bar / status-item fragments (search, input menu, clock,
        // Wi-Fi, ...) are not app windows: never show them rootless.
        // Right-click menus (101), dialogs, sheets and popovers below
        // the menu bar still pass.
        if (layerValue == 25 && rect.origin.y <= 0 && rect.size.height <= 32) continue;
        if (layerValue == 24) continue; // menu bar itself
        // Title-bar-height fragments (screen-sharing/status pills that
        // some apps own at layer 0) are not usable app windows.
        if (layerValue == 0 && rect.size.height < 40) continue;

        if (!g_window_bounds) g_window_bounds = [NSMutableDictionary dictionary];
        if (!g_window_pids) g_window_pids = [NSMutableDictionary dictionary];
        g_window_bounds[@(wid)] = [NSValue valueWithRect:NSRectFromCGRect(rect)];
        g_window_pids[@(wid)] = @(pid);
        [current addObject:@(wid)];

        // Bundle ID rides after a newline in the title payload so the
        // host can set Wayland app_id / X11 WM_CLASS to the app's
        // desktop entry (taskbar icon + grouping, children included).
        static NSMutableDictionary<NSNumber *, NSString *> *bundleCache = nil;
        if (!bundleCache) bundleCache = [NSMutableDictionary dictionary];
        NSString *bundleId = bundleCache[@(pid)];
        if (!bundleId) {
            NSRunningApplication *app =
                [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pid];
            bundleId = app.bundleIdentifier ?: @"";
            bundleCache[@(pid)] = bundleId;
        }
        NSString *titleWithBundle = bundleId.length
            ? [NSString stringWithFormat:@"%@\n%@", name, bundleId] : name;
        const char *titleUtf8 = titleWithBundle.UTF8String ?: "";
        uint16_t titleLen = (uint16_t)strnlen(titleUtf8, 512);

        LsmWindowDescriptor desc = {0};
        desc.window_id = wid;
        desc.pid = pid;
        desc.style_flags = layerValue == 0 ? 0x7 : 0x27; // +popup for transient
        desc.x = (int32_t)rect.origin.x;
        desc.y = (int32_t)rect.origin.y;
        desc.width = (int32_t)rect.size.width;
        desc.height = (int32_t)rect.size.height;
        desc.scale_factor = g_capture_density;
        desc.visible = 1;
        if (!focusAssigned && layerValue == 0 &&
            rect.size.width >= 200 && rect.size.height >= 100) {
            desc.focused = 1;
            focusAssigned = YES;
        }
        desc.title_len = titleLen;

        NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(desc) + titleLen];
        [buf appendBytes:&desc length:sizeof(desc)];
        if (titleLen > 0) [buf appendBytes:titleUtf8 length:titleLen];
        send_frame(fd, 2 /* Window */, 0x0102 /* WindowUpdated */, buf.bytes, (uint32_t)buf.length);

        // Focused window and transient surfaces capture every tick;
        // unfocused windows every 3rd tick so animation in the window
        // being used is not starved by background windows.
        if (desc.focused) { focusedWid = wid; focusedRect = rect; }
        BOOL urgent = desc.focused || layerValue != 0;
        [captureQueue addObject:@{
            @"wid": @(wid),
            @"rect": [NSValue valueWithRect:NSRectFromCGRect(rect)],
            @"urgent": @(urgent),
        }];
    }

#if LSM_HAVE_SCK
    ensure_focus_stream(focusedWid, focusedRect, g_capture_density);
    if (g_focus_stream && g_focus_stream.frameCount > 0) {
        NSData *full = nil; uint32_t fw = 0, fh2 = 0;
        @synchronized (g_focus_stream) {
            if (g_focus_stream.dirty) {
                full = g_focus_stream.latestFrame;
                fw = g_focus_stream.frameW; fh2 = g_focus_stream.frameH;
                g_focus_stream.dirty = NO;
            }
        }
        if (full) {
            // Crop every window from the display frame (row memcpy).
            const uint8_t *src = full.bytes;
            for (NSDictionary *job in captureQueue) {
                CGRect r = [job[@"rect"] rectValue];
                float d = g_capture_density;
                int32_t x = (int32_t)lround(r.origin.x * d);
                int32_t y = (int32_t)lround(r.origin.y * d);
                uint32_t w = (uint32_t)lround(r.size.width * d);
                uint32_t h = (uint32_t)lround(r.size.height * d);
                if (x < 0) { w = (uint32_t)MAX(0, (int32_t)w + x); x = 0; }
                if (y < 0) { h = (uint32_t)MAX(0, (int32_t)h + y); y = 0; }
                if (x + (int32_t)w > (int32_t)fw) w = fw - (uint32_t)x;
                if (y + (int32_t)h > (int32_t)fh2) h = fh2 - (uint32_t)y;
                if (w == 0 || h == 0) continue;
                uint32_t stride = w * 4;
                NSMutableData *data = [NSMutableData dataWithLength:
                    sizeof(LsmWindowFrameHeader) + (size_t)stride * h];
                LsmWindowFrameHeader *fh = (LsmWindowFrameHeader *)data.mutableBytes;
                fh->window_id = [job[@"wid"] unsignedLongLongValue];
                fh->width = w; fh->height = h; fh->stride = stride;
                fh->pixel_format = 0; fh->dirty_w = w; fh->dirty_h = h;
                uint8_t *dst = (uint8_t *)data.mutableBytes + sizeof(LsmWindowFrameHeader);
                for (uint32_t row = 0; row < h; row++)
                    memcpy(dst + (size_t)row * stride,
                           src + ((size_t)(y + row) * fw + x) * 4, stride);
                send_frame(fd, 2, 0x0103, data.bytes, (uint32_t)data.length);
            }
        }
        captureQueue = [NSMutableArray array]; // streamed; no polling
    } else {
        if (g_focus_stream &&
            [g_focus_stream.startedAt timeIntervalSinceNow] < -3.0) {
            NSLog(@"[lsm-guest-agent] display stream no frames in 3s; polling fallback");
            [g_focus_stream.stream stopCaptureWithCompletionHandler:nil];
            g_focus_stream.failed = YES; // ensure_* backs off 60 s
            g_stream_last_fail = [NSDate date];
        }
        // Polling fallback: urgent windows every tick, others 1/10.
        NSMutableArray *rest = [NSMutableArray array];
        for (NSDictionary *job in captureQueue)
            if ([job[@"urgent"] boolValue] || (syncTick % 10) == 0)
                [rest addObject:job];
        captureQueue = rest;
    }
#endif
    // Capture pipeline: two captures in flight. Screenshot capture
    // latency is ~100 ms in this guest; overlapping two keeps the
    // presented rate near 20 fps instead of 10 when latency-bound.
    // Identical frames (sampled FNV hash) are not re-sent.
    {
        static NSMutableArray *pending = nil; // @{group, frames}
        if (!pending) pending = [NSMutableArray array];
        // Send completed oldest captures (wait only for the oldest
        // when two are already in flight).
        while (pending.count >= 2) {
            NSDictionary *slot = pending[0];
            dispatch_group_wait(slot[@"group"], DISPATCH_TIME_FOREVER);
            for (id frame in slot[@"frames"]) {
                if (frame == [NSNull null]) continue;
                NSData *data = frame;
                send_frame(fd, 2, 0x0103, data.bytes, (uint32_t)data.length);
            }
            [pending removeObjectAtIndex:0];
        }
        if (captureQueue.count > 0) {
            NSUInteger qn = captureQueue.count;
            NSMutableArray<NSData *> *frames = [NSMutableArray arrayWithCapacity:qn];
            for (NSUInteger i = 0; i < qn; i++) [frames addObject:(id)[NSNull null]];
            NSArray *jobs = [captureQueue copy];
            dispatch_group_t group = dispatch_group_create();
            static NSMutableDictionary<NSNumber *, NSNumber *> *frameHashes = nil;
            if (!frameHashes) frameHashes = [NSMutableDictionary dictionary];
            dispatch_group_async(group,
                dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                dispatch_apply(qn, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                               ^(size_t idx) {
                    @autoreleasepool {
                    NSDictionary *job = jobs[idx];
                    uint64_t wid = [job[@"wid"] unsignedLongLongValue];
                    CGRect rect = [job[@"rect"] rectValue];
                    typedef CGImageRef (*CreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);
                    static CreateImageFn create_image = NULL;
                    static dispatch_once_t once;
                    dispatch_once(&once, ^{
                        void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
                        if (cg) create_image = (CreateImageFn)dlsym(cg, "CGWindowListCreateImage");
                    });
                    CGImageRef img = NULL;
#if LSM_HAVE_SCK
                    if (g_capture_density > 1.01f)
                        img = sck_capture_window(wid, rect, g_capture_density);
#endif
                    if (!img && create_image) img = create_image(
                        CGRectNull, kCGWindowListOptionIncludingWindow, (CGWindowID)wid,
                        kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution);
                    if (!img) return;
                    uint32_t w = (uint32_t)CGImageGetWidth(img);
                    uint32_t h = (uint32_t)CGImageGetHeight(img);
                    uint32_t stride = w * 4;
                    if (w > 0 && h > 0 && (size_t)stride * h <= 32 * 1024 * 1024) {
                        NSMutableData *frameData = [NSMutableData dataWithLength:sizeof(LsmWindowFrameHeader) + (size_t)stride * h];
                        LsmWindowFrameHeader *fh = (LsmWindowFrameHeader *)frameData.mutableBytes;
                        fh->window_id = wid; fh->width = w; fh->height = h;
                        fh->stride = stride; fh->pixel_format = 0;
                        fh->dirty_w = w; fh->dirty_h = h;
                        uint8_t *pixels = (uint8_t *)frameData.mutableBytes + sizeof(LsmWindowFrameHeader);
                        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                        CGContextRef ctx = CGBitmapContextCreate(
                            pixels, w, h, 8, stride, cs,
                            kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
                        if (ctx) {
                            CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
                            CGContextRelease(ctx);
                            uint64_t hash = 1469598103934665603ULL ^ ((uint64_t)w << 32 | h);
                            uint32_t rows = h < 64 ? h : 64;
                            for (uint32_t r = 0; r < rows; r++) {
                                const uint8_t *row = pixels + (size_t)(r * h / rows) * stride;
                                for (uint32_t x = 0; x < stride; x += 16) {
                                    hash ^= row[x];
                                    hash *= 1099511628211ULL;
                                }
                            }
                            @synchronized (frameHashes) {
                                if ([frameHashes[@(wid)] unsignedLongLongValue] == hash) {
                                    CGColorSpaceRelease(cs);
                                    CGImageRelease(img);
                                    return;
                                }
                                frameHashes[@(wid)] = @(hash);
                            }
                            @synchronized (frames) { frames[idx] = frameData; }
                        }
                        CGColorSpaceRelease(cs);
                    }
                    CGImageRelease(img);
                    }
                });
            });
            [pending addObject:@{@"group": group, @"frames": frames}];
        }
    }
    // Windows that vanished since the last sync (closed, minimized to
    // the Dock, app quit) must be destroyed on the host, otherwise the
    // Linux window and /api/windows entry linger forever.
    for (NSNumber *known in [g_known_windows copy]) {
        if (![current containsObject:known]) {
            uint64_t wid = known.unsignedLongLongValue;
            send_frame(fd, 2 /* Window */, 0x0101 /* WindowDestroyed */,
                       &wid, sizeof(wid));
            [g_window_bounds removeObjectForKey:known];
            [g_window_pids removeObjectForKey:known];
        }
    }
    [g_known_windows setSet:current];
    CFRelease(list);
}

// Drain every queued host input frame. The old loop read one frame per
// window-sync iteration, so a mouse-move flood queued clicks/keys behind
// thousands of moves and they appeared dead. Moves are coalesced to the
// latest one; buttons/keys/scroll/actions are never dropped or reordered
// behind moves. Returns NO when the host disconnected.
static BOOL drain_input(int client, NSInteger *pasteboardCount) {
    BOOL haveMove = NO;
    LsmInputMouseMoveEvent pendingMove = {0};
    for (int budget = 0; budget < 512; budget++) {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(client, &rfds);
        struct timeval tv = {0, 0};
        if (select(client + 1, &rfds, NULL, NULL, &tv) <= 0) break;
        LsmFrameHeader hdr;
        ssize_t r = recv(client, &hdr, sizeof(hdr), MSG_WAITALL);
        if (r <= 0) return NO;
        if (hdr.magic != LSM_MAGIC || hdr.payload_size > 1024 * 1024) continue;
        uint8_t *payload = hdr.payload_size ? malloc(hdr.payload_size) : NULL;
        if (payload && recv(client, payload, hdr.payload_size, MSG_WAITALL) <= 0) {
            free(payload); return NO;
        }
        if (hdr.type == 0x0121 && hdr.payload_size == sizeof(LsmInputMouseMoveEvent)) {
            pendingMove = *(const LsmInputMouseMoveEvent *)payload;
            haveMove = YES;
        } else {
            if (haveMove) { inject_mouse_move(&pendingMove); haveMove = NO; }
            if (hdr.type == 0x0120 && hdr.payload_size == sizeof(LsmInputKeyEvent)) {
                inject_key_event((const LsmInputKeyEvent *)payload);
            } else if (hdr.type == 0x0122 && hdr.payload_size == sizeof(LsmInputMouseButtonEvent)) {
                inject_mouse_button((const LsmInputMouseButtonEvent *)payload);
            } else if (hdr.type == 0x0123 && hdr.payload_size == sizeof(LsmInputScrollEvent)) {
                inject_scroll((const LsmInputScrollEvent *)payload);
            } else if (hdr.type == 0x0125 && hdr.payload_size == sizeof(LsmWindowActionEvent)) {
                inject_window_action((const LsmWindowActionEvent *)payload);
            } else if (hdr.type == 0x0126 && hdr.payload_size >= sizeof(float)) {
                float d = *(const float *)payload;
                if (d >= 1.0f && d <= 2.0f) g_capture_density = d;
            } else if (hdr.type == 0x0124 && hdr.payload_size > 0) {
                // InputText: UTF-8 text (host IME commit) as unicode key events.
                NSString *text = [[NSString alloc] initWithBytes:payload
                    length:hdr.payload_size encoding:NSUTF8StringEncoding];
                if (text.length) {
                    UniChar buf[64];
                    NSUInteger n = MIN(text.length, (NSUInteger)64);
                    [text getCharacters:buf range:NSMakeRange(0, n)];
                    CGEventRef down = CGEventCreateKeyboardEvent(NULL, 0, true);
                    CGEventRef up = CGEventCreateKeyboardEvent(NULL, 0, false);
                    if (down && up) {
                        CGEventKeyboardSetUnicodeString(down, n, buf);
                        CGEventKeyboardSetUnicodeString(up, n, buf);
                        CGEventPost(kCGHIDEventTap, down);
                        CGEventPost(kCGHIDEventTap, up);
                    }
                    if (down) CFRelease(down);
                    if (up) CFRelease(up);
                }
            } else if (hdr.type == 0x0201 && hdr.payload_size > 0) {
                NSString *text = [[NSString alloc] initWithBytes:payload
                    length:hdr.payload_size encoding:NSUTF8StringEncoding];
                if (text) {
                    NSPasteboard *pb = [NSPasteboard generalPasteboard];
                    [pb clearContents];
                    [pb setString:text forType:NSPasteboardTypeString];
                    *pasteboardCount = pb.changeCount;
                }
            } else if (hdr.type == 0x0010 && hdr.payload_size > 0) {
                NSString *text = [[NSString alloc] initWithBytes:payload length:hdr.payload_size encoding:NSUTF8StringEncoding];
                NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
                NSString *appPath = lines.count > 1 ? lines.lastObject : text;
                if ([appPath hasPrefix:@"/"]) {
                    NSURL *url = [NSURL fileURLWithPath:appPath];
                    [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                                          configuration:[NSWorkspaceOpenConfiguration configuration]
                                                      completionHandler:nil];
                } else if (lines.firstObject.length > 0) {
                    NSURL *url = [[NSWorkspace sharedWorkspace]
                        URLForApplicationWithBundleIdentifier:lines.firstObject];
                    if (url) [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                                          configuration:[NSWorkspaceOpenConfiguration configuration]
                                                      completionHandler:nil];
                }
            }
        }
        free(payload);
    }
    if (haveMove) inject_mouse_move(&pendingMove);
    return YES;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        int port = 4445;
        if (argc >= 2) port = atoi(argv[1]);

        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons((uint16_t)port);

        if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 4) != 0) {
            NSLog(@"[lsm-guest-agent] Failed to bind port %d", port);
            return 1;
        }
        NSLog(@"[lsm-guest-agent] Listening on port %d for Windows LSM host...", port);

        while (1) {
            int client = accept(listen_fd, NULL, NULL);
            if (client < 0) continue;
            NSLog(@"[lsm-guest-agent] Host connected.");

            NSInteger lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
            int lastPerm = -1; int permTick = 0;
            while (1) {
                @autoreleasepool {
                    // Report Screen Recording permission state; the user
                    // grants it in macOS Settings. Never request or bypass.
                    if ((permTick++ % 60) == 0) {
                        int granted = CGPreflightScreenCaptureAccess() ? 1 : 0;
                        int ax = AXIsProcessTrusted() ? 1 : 0;
                        int post = CGPreflightPostEventAccess() ? 1 : 0;
                        int state = granted | (ax << 1) | (post << 2);
                        if (state != lastPerm) {
                            lastPerm = state;
                            char msg[160];
                            snprintf(msg, sizeof(msg),
                                "agent_version=%s screen_recording=%s accessibility=%s post_event=%s",
                                LSM_AGENT_VERSION,
                                granted ? "granted" : "denied",
                                ax ? "granted" : "denied",
                                post ? "granted" : "denied");
                            NSLog(@"[lsm-guest-agent] %s", msg);
                            send_frame(client, 1 /* Control */, 0x0017 /* GuestStats */,
                                       msg, (uint32_t)strlen(msg));
                        }
                    }
                    if (!drain_input(client, &lastPasteboardCount)) break;
                    sync_visible_windows(client);

                    // Sync macOS clipboard -> Windows host
                    NSPasteboard *pb = [NSPasteboard generalPasteboard];
                    if (pb.changeCount != lastPasteboardCount) {
                        lastPasteboardCount = pb.changeCount;
                        NSString *str = [pb stringForType:NSPasteboardTypeString];
                        if (str) {
                            const char *utf8 = str.UTF8String;
                            send_frame(client, 3 /* Clipboard */, 0x0201 /* ClipboardData */,
                                       utf8, (uint32_t)strlen(utf8));
                        }
                    }

                    // Drain all queued input first (clicks/keys must not
                    // queue behind mouse moves), then pace ~60 Hz.
                    if (!drain_input(client, &lastPasteboardCount)) break;
                    fd_set rfds; FD_ZERO(&rfds); FD_SET(client, &rfds);
                    struct timeval tv = {0, 8000};
                    select(client + 1, &rfds, NULL, NULL, &tv);
                }
            }
            close(client);
            NSLog(@"[lsm-guest-agent] Host disconnected.");
        }
    }
    return 0;
}
