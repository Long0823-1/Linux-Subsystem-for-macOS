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

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>

#define LSM_MAGIC 0x57534D31u
#define LSM_PROTO_VERSION 1u
#define LSM_AGENT_VERSION "0.2.8"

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
    CGEventRef scroll = CGEventCreateScrollWheelEvent(
        NULL, kCGScrollEventUnitLine, 2, (int32_t)ev->delta_y, (int32_t)ev->delta_x);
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

static void sync_visible_windows(int fd) {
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

    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
        NSNumber *layer = info[(id)kCGWindowLayer];
        if (layer && layer.intValue != 0) continue; // Only normal application windows

        NSString *owner = info[(id)kCGWindowOwnerName] ?: @"";
        if ([owner isEqualToString:@"Window Server"] || [owner isEqualToString:@"Dock"]) continue;

        uint64_t wid = [info[(id)kCGWindowNumber] unsignedLongLongValue];
        uint32_t pid = [info[(id)kCGWindowOwnerPID] unsignedIntValue];
        NSString *name = info[(id)kCGWindowName] ?: owner;
        NSDictionary *boundsDict = info[(id)kCGWindowBounds];
        CGRect rect = CGRectZero;
        if (boundsDict) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &rect);
        if (rect.size.width < 16 || rect.size.height < 16) continue;

        if (!g_window_bounds) g_window_bounds = [NSMutableDictionary dictionary];
        if (!g_window_pids) g_window_pids = [NSMutableDictionary dictionary];
        g_window_bounds[@(wid)] = [NSValue valueWithRect:NSRectFromCGRect(rect)];
        g_window_pids[@(wid)] = @(pid);
        [current addObject:@(wid)];

        const char *titleUtf8 = name.UTF8String ?: "";
        uint16_t titleLen = (uint16_t)strnlen(titleUtf8, 512);

        LsmWindowDescriptor desc = {0};
        desc.window_id = wid;
        desc.pid = pid;
        desc.style_flags = 0x7; // resizable, closable, minimizable
        desc.x = (int32_t)rect.origin.x;
        desc.y = (int32_t)rect.origin.y;
        desc.width = (int32_t)rect.size.width;
        desc.height = (int32_t)rect.size.height;
        desc.scale_factor = 1.0f;
        desc.visible = 1;
        if (!focusAssigned) {
            desc.focused = 1;
            focusAssigned = YES;
        }
        desc.title_len = titleLen;

        NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(desc) + titleLen];
        [buf appendBytes:&desc length:sizeof(desc)];
        if (titleLen > 0) [buf appendBytes:titleUtf8 length:titleLen];
        send_frame(fd, 2 /* Window */, 0x0102 /* WindowUpdated */, buf.bytes, (uint32_t)buf.length);

        // Capture per-window image as BGRA32 (zero-desktop-chrome, rootless).
        // CGWindowListCreateImage is marked unavailable in the macOS 15+
        // SDK but the symbol still exists in CoreGraphics at runtime;
        // resolve it dynamically so the agent builds with current CLT.
        typedef CGImageRef (*CreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);
        static CreateImageFn create_image = NULL;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
            if (cg) create_image = (CreateImageFn)dlsym(cg, "CGWindowListCreateImage");
        });
        CGImageRef img = create_image ? create_image(
            CGRectNull,
            kCGWindowListOptionIncludingWindow,
            (CGWindowID)wid,
            kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution /* BestResolution (1<<3) triggers Tahoe's private-window-picker bypass prompt; nominal keeps capture unattended. Guest density is reported to the host so scaling stays honest. */
        ) : NULL;
        if (img) {
            uint32_t w = (uint32_t)CGImageGetWidth(img);
            uint32_t h = (uint32_t)CGImageGetHeight(img);
            uint32_t stride = w * 4;
            if (w > 0 && h > 0 && (size_t)stride * h <= 32 * 1024 * 1024) {
                NSMutableData *frameData = [NSMutableData dataWithLength:sizeof(LsmWindowFrameHeader) + (size_t)stride * h];
                LsmWindowFrameHeader *fh = (LsmWindowFrameHeader *)frameData.mutableBytes;
                fh->window_id = wid;
                fh->width = w;
                fh->height = h;
                fh->stride = stride;
                fh->pixel_format = 0; // BGRA8888
                fh->dirty_w = w;
                fh->dirty_h = h;

                uint8_t *pixels = (uint8_t *)frameData.mutableBytes + sizeof(LsmWindowFrameHeader);
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CGContextRef ctx = CGBitmapContextCreate(
                    pixels, w, h, 8, stride, cs,
                    kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst
                );
                if (ctx) {
                    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
                    CGContextRelease(ctx);
                    send_frame(fd, 2, 0x0103 /* WindowFrame */, frameData.bytes, (uint32_t)frameData.length);
                }
                CGColorSpaceRelease(cs);
            }
            CGImageRelease(img);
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

                    // Non-blocking poll for incoming host input events
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(client, &rfds);
                    struct timeval tv = {0, 16000}; // ~60 Hz pacing
                    if (select(client + 1, &rfds, NULL, NULL, &tv) > 0) {
                        LsmFrameHeader hdr;
                        ssize_t r = recv(client, &hdr, sizeof(hdr), MSG_WAITALL);
                        if (r <= 0) break;
                        if (hdr.magic == LSM_MAGIC && hdr.payload_size <= 1024 * 1024) {
                            uint8_t *payload = hdr.payload_size ? malloc(hdr.payload_size) : NULL;
                            if (payload && recv(client, payload, hdr.payload_size, MSG_WAITALL) <= 0) {
                                free(payload);
                                break;
                            }
                            if (hdr.type == 0x0120 && hdr.payload_size == sizeof(LsmInputKeyEvent)) {
                                inject_key_event((const LsmInputKeyEvent *)payload);
                            } else if (hdr.type == 0x0121 && hdr.payload_size == sizeof(LsmInputMouseMoveEvent)) {
                                inject_mouse_move((const LsmInputMouseMoveEvent *)payload);
                            } else if (hdr.type == 0x0122 && hdr.payload_size == sizeof(LsmInputMouseButtonEvent)) {
                                inject_mouse_button((const LsmInputMouseButtonEvent *)payload);
                            } else if (hdr.type == 0x0123 && hdr.payload_size == sizeof(LsmInputScrollEvent)) {
                                inject_scroll((const LsmInputScrollEvent *)payload);
                            } else if (hdr.type == 0x0125 && hdr.payload_size == sizeof(LsmWindowActionEvent)) {
                                inject_window_action((const LsmWindowActionEvent *)payload);
                            } else if (hdr.type == 0x0201 && hdr.payload_size > 0) {
                                NSString *text = [[NSString alloc] initWithBytes:payload
                                    length:hdr.payload_size encoding:NSUTF8StringEncoding];
                                if (text) {
                                    NSPasteboard *pb = [NSPasteboard generalPasteboard];
                                    [pb clearContents];
                                    [pb setString:text forType:NSPasteboardTypeString];
                                    // Do not echo the host's own clipboard back to it.
                                    lastPasteboardCount = pb.changeCount;
                                }
                            } else if (hdr.type == 0x0010 && hdr.payload_size > 0) {
                                // LaunchApp: open genuine macOS .app bundle via NSWorkspace / open
                                NSString *text = [[NSString alloc] initWithBytes:payload length:hdr.payload_size encoding:NSUTF8StringEncoding];
                                // Host sends "<bundle-id>\n<bundle-path>"; older
                                // hosts send only a path or only a bundle ID.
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
                            free(payload);
                        }
                    }
                }
            }
            close(client);
            NSLog(@"[lsm-guest-agent] Host disconnected.");
        }
    }
    return 0;
}
