// LSM Guest Integration Agent (macOS x86_64 / arm64)
// Connects to Windows host lsmd.exe over virtio-net/vsock TCP bridge (port 4445).
// Discovers genuine macOS application windows via CoreGraphics / AppKit,
// streams per-window surfaces to LSM DirectComposition compositor,
// injects host keyboard/mouse/scroll events via CGEventPost,
// syncs NSPasteboard <-> Windows Clipboard, and launches .app bundles
// (routing ARM64-only binaries through rebar/maclator when on x86_64 guest).

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
// Two flavors from this one source, same wire protocol:
//  - modern (default): minOS 14, ScreenCaptureKit streams.
//  - legacy (-DLSM_LEGACY_AGENT=1): minOS 10.11, no ScreenCaptureKit /
//    CoreMedia / CoreVideo; per-window capture falls back to
//    CGWindowListCreateImage polling. One legacy binary serves
//    10.11..13.x; the installer picks it below macOS 14.
#if !LSM_LEGACY_AGENT && __has_include(<ScreenCaptureKit/ScreenCaptureKit.h>)
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#define LSM_HAVE_SCK 1
#else
#define LSM_HAVE_SCK 0
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <zlib.h>
#include <compression.h>

#define LSM_MAGIC 0x57534D31u
#define LSM_PROTO_VERSION 1u
#define LSM_AGENT_VERSION "0.3.35"

// Self-pipe waking the sync loop the moment an SCK complete frame
// lands. The pacing select() only watched the host socket, so a
// frame arriving during the 1 ms flowing wait (or the 8 ms idle
// wait) sat until the wait expired -- mean ~0.5 ms added to every
// frame period at ~50 fps. The callback writes one byte
// (non-blocking; a full pipe already means "wake up").
static int g_wake_pipe[2] = {-1, -1};
static void lsm_wake_sync_loop(void) {
    if (g_wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_wake_pipe[1], &b, 1);
        (void)r;
    }
}

// Diagnostic capture switches (60 fps investigation, 2026-12-08):
// trigger files under ~/.local/share/lsm/ select capture variants
// at stream creation / frame processing so supply rates can be
// A/B measured on the live guest without rebuilding. Cached 1 s.
static BOOL lsm_trigger(NSString *name) {
    static NSMutableDictionary<NSString *, NSNumber *> *cache = nil;
    static NSDate *cacheAt = nil;
    if (!cache || [cacheAt timeIntervalSinceNow] < -1.0) {
        cache = [NSMutableDictionary dictionary];
        cacheAt = [NSDate date];
    }
    NSNumber *v = cache[name];
    if (!v) {
        NSString *p = [[NSHomeDirectory()
            stringByAppendingPathComponent:@".local/share/lsm"]
            stringByAppendingPathComponent:name];
        v = @([[NSFileManager defaultManager] fileExistsAtPath:p]);
        cache[name] = v;
    }
    return v.boolValue;
}
// WindowManager (Stage Manager) crash-loop self-heal. Measured on
// macOS 27.2.1 under hao translation (2026-12-11): WindowManager
// SIGILLs inside libhao (hao_read_guarded/class_seen), launchd
// throttles its respawn (minimum runtime 1200 s), and every app's
// first NSWindow init then blocks in a synchronous XPC
// -[WMClientWindowManager stages] call until the throttle expires
// -- Safari/Notes/Music/Preview/Calculator ran for minutes with no
// window, and AX raise/move/close against a window whose app was
// parked in that call did nothing. Booting the dead agent out of
// the GUI domain removes its Mach endpoints, so the stages query
// fails immediately and window creation proceeds (verified: a
// hung Calculator launch produced its window at once after
// bootout; `launchctl disable` does NOT help, the endpoint stays
// and the sync XPC still queues). Only act when launchd reports a
// crash loop with no live pid, so a healthy WindowManager (Stage
// Manager/tiling on a normal guest) is never touched. Bootout is
// per-login-session; this check runs at agent start and every
// 60 s, so a fresh login that crash-loops again is healed again.
static NSString *lsm_launchctl_output(NSArray<NSString *> *args) {
    NSTask *task = [[NSTask alloc] init];
#if LSM_LEGACY_AGENT
    task.launchPath = @"/bin/launchctl";
#else
    task.executableURL = [NSURL fileURLWithPath:@"/bin/launchctl"];
#endif
    task.arguments = args;
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = [NSPipe pipe];
#if LSM_LEGACY_AGENT
    @try { [task launch]; } @catch (NSException *e) { return nil; }
#else
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) return nil;
#endif
    NSData *data = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}
static void lsm_heal_windowmanager_crash_loop(void) {
    static double lastBootoutAt = 0;
    NSString *domain = [NSString stringWithFormat:@"gui/%d/com.apple.WindowManager.agent",
                        (int)getuid()];
    NSString *out = lsm_launchctl_output(@[@"print", domain]);
    if (!out.length) return; // already booted out / no such service
    NSInteger crashes = -1;
    BOOL running = NO;
    for (NSString *line in [out componentsSeparatedByString:@"\n"]) {
        NSString *t = [line stringByTrimmingCharactersInSet:
                       NSCharacterSet.whitespaceCharacterSet];
        if ([t hasPrefix:@"successive crashes ="])
            crashes = [t componentsSeparatedByString:@"="].lastObject.integerValue;
        if ([t hasPrefix:@"state = running"] || [t hasPrefix:@"pid ="])
            running = YES;
    }
    if (crashes < 3 || running) return;
    double now = CACurrentMediaTime();
    if (now - lastBootoutAt < 600.0) return;
    lastBootoutAt = now;
    NSLog(@"[lsm-guest-agent] WindowManager crash loop (successive crashes=%ld, "
          @"not running); booting it out so NSWindow creation does not "
          @"block on its stages XPC", (long)crashes);
    lsm_launchctl_output(@[@"bootout", domain]);
}
static void lsm_start_windowmanager_watch(void) {
    static dispatch_source_t timer = nil;
    if (timer) return;
    dispatch_queue_t q = dispatch_queue_create("com.lsm.windowmanager-watch",
                                               DISPATCH_QUEUE_SERIAL);
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW,
                              60 * NSEC_PER_SEC, 5 * NSEC_PER_SEC);
    dispatch_source_set_event_handler(timer, ^{
        @autoreleasepool { lsm_heal_windowmanager_crash_loop(); }
    });
    dispatch_resume(timer);
}

// Focused-stream minimumFrameInterval rate. 240 Hz is the default
// (guest display at 240 Hz); the fps-intervalNN triggers probe
// whether a different capture phase against the app's 60 Hz
// update grid reduces identical-frame drops.
static int lsm_focused_rate_hz(void) {
    if (lsm_trigger(@"fps-interval60")) return 60;
    if (lsm_trigger(@"fps-interval90")) return 90;
    if (lsm_trigger(@"fps-interval120")) return 120;
    if (lsm_trigger(@"fps-interval144")) return 144;
    if (lsm_trigger(@"fps-interval180")) return 180;
    if (lsm_trigger(@"fps-interval480")) return 480;
    return 240;
}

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
static NSMutableDictionary<NSNumber *, NSValue *> *g_zoom_restore_bounds = nil;
static NSMutableSet<NSNumber *> *g_known_windows = nil;
static NSMutableDictionary<NSNumber *, NSString *> *g_desc_cache = nil;
static NSMutableDictionary<NSNumber *, NSString *> *g_window_titles = nil;
static NSMutableDictionary<NSNumber *, NSNumber *> *g_window_layers = nil;
// Frontmost normal window per the last enumeration (CGWindowList is
// front-to-back). Input for any other window must raise it first:
// guest windows overlap each other even when their host windows are
// apart, so a coordinate click/key/scroll otherwise lands on the
// last-opened app covering the target (user report 2026-12-09).
static uint64_t g_frontmost_wid = 0;
static BOOL ax_raise_window(uint64_t wid);
static BOOL ensure_window_frontmost(uint64_t wid) {
    if (!wid || wid == g_frontmost_wid) return NO;
    NSNumber *layer = g_window_layers[@(wid)];
    if (layer && layer.intValue != 0) return NO; // menu/popover/dialog
    return ax_raise_window(wid);
}
static NSMutableSet<NSNumber *> *g_minimized_windows = nil;
static NSMutableDictionary<NSNumber *, NSValue *> *g_normal_bounds = nil;
static NSMutableDictionary<NSNumber *, NSValue *> *g_last_rect = nil;
// Host-requested capture density (frame pixels per macOS point), set from
// the host monitor scale. 1 = nominal capture; >1 uses ScreenCaptureKit
// scaled capture (public API, existing Screen Recording grant) instead
// of CGWindowListCreateImage BestResolution, which triggers Tahoe's
// private-window-picker prompt. True sharpness above 1x also needs a
// HiDPI guest display mode; on a 1x guest display WindowServer upscales.
static float g_capture_density = 1.0f;
// Desktop mode on the host: rootless windows are not shown, so the
// guest must not capture/share the screen at all. Host sends
// SetRootlessVisible (0x0127) on mode change and periodically.
static BOOL g_rootless_visible = YES;
// Guest visual-effects performance mode (host setting, 0x0128):
// 0=off (stock visuals), 1=balanced, 2=performance. WindowServer
// compositing is the presented-FPS ceiling, so trimming guest
// animations/transparency buys frames. -1 = not yet applied.
static int g_guest_performance = -1;
static void lsm_pref_set(CFStringRef domain, CFStringRef key, CFTypeRef value) {
    // NULL value deletes the key (back to the macOS default).
    CFPreferencesSetValue(key, value, domain,
                          kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser,
                             kCFPreferencesAnyHost);
}
static void lsm_apply_guest_performance(int mode) {
    if (mode == g_guest_performance) return;
    g_guest_performance = mode;
    BOOL balanced = mode >= 1, perf = mode >= 2;
    // Balanced: window/Dock/Finder animations off. Measured
    // +2 presented fps (rAF, Wayland density 1.0, 2026-12-08)
    // with no visible change beyond snappier windows.
    lsm_pref_set(kCFPreferencesAnyApplication,
                 CFSTR("NSAutomaticWindowAnimationsEnabled"),
                 balanced ? kCFBooleanFalse : NULL);
    lsm_pref_set(kCFPreferencesAnyApplication, CFSTR("NSWindowResizeTime"),
                 balanced ? (__bridge CFTypeRef)@0.001 : NULL);
    lsm_pref_set(kCFPreferencesAnyApplication,
                 CFSTR("NSScrollAnimationEnabled"),
                 perf ? kCFBooleanFalse : NULL);
    lsm_pref_set(CFSTR("com.apple.dock"), CFSTR("launchanim"),
                 balanced ? kCFBooleanFalse : NULL);
    lsm_pref_set(CFSTR("com.apple.dock"), CFSTR("magnification"),
                 balanced ? kCFBooleanFalse : NULL);
    lsm_pref_set(CFSTR("com.apple.dock"), CFSTR("autohide-delay"),
                 perf ? (__bridge CFTypeRef)@0 : NULL);
    lsm_pref_set(CFSTR("com.apple.dock"), CFSTR("autohide-time-modifier"),
                 perf ? (__bridge CFTypeRef)@0 : NULL);
    lsm_pref_set(CFSTR("com.apple.dock"),
                 CFSTR("expose-animation-duration"),
                 perf ? (__bridge CFTypeRef)@0.1 : NULL);
    lsm_pref_set(CFSTR("com.apple.finder"), CFSTR("DisableAllAnimations"),
                 balanced ? kCFBooleanTrue : NULL);
    // Performance: reduced transparency/motion. Write both the
    // com.apple.Accessibility mirror and com.apple.universalaccess
    // itself: older provisioning hardcoded universalaccess=true, and
    // clearing only the mirror left the Dock/menu bar solid in
    // balanced/off mode (Golden Gate, measured 2026-12-15).
    lsm_pref_set(CFSTR("com.apple.Accessibility"),
                 CFSTR("ReduceTransparencyEnabled"),
                 perf ? kCFBooleanTrue : kCFBooleanFalse);
    lsm_pref_set(CFSTR("com.apple.Accessibility"),
                 CFSTR("ReduceMotionEnabled"),
                 perf ? kCFBooleanTrue : kCFBooleanFalse);
    lsm_pref_set(CFSTR("com.apple.universalaccess"),
                 CFSTR("reduceTransparency"),
                 perf ? kCFBooleanTrue : kCFBooleanFalse);
    lsm_pref_set(CFSTR("com.apple.universalaccess"),
                 CFSTR("reduceMotion"),
                 perf ? kCFBooleanTrue : kCFBooleanFalse);
    NSLog(@"[lsm-guest-agent] guest performance mode -> %d", mode);
    // Dock/Finder read these at launch; restart them so the change
    // is live without a re-login. They relaunch automatically.
    system("/usr/bin/killall Dock Finder >/dev/null 2>&1");
}

static uint32_t g_seq = 1;
// Frame-path statistics, logged every ~5 s so smoothness work is driven
// by numbers (capture latency, frames/bytes sent, stream health).
static uint64_t g_stat_frames_sent = 0;
static uint64_t g_stat_bytes_sent = 0;
static double g_stat_capture_ms = 0;
static uint64_t g_stat_captures = 0;
static NSDate *g_stat_since = nil;

// Private AX API: exact window-id match (position matching misses when
// WindowServer reports shadow-inset bounds differently from AX).
extern AXError _AXUIElementGetWindow(AXUIElementRef element, uint32_t *windowID);
static BOOL ax_window_matches(AXUIElementRef win, uint64_t wid, NSRect r) {
    uint32_t axWid = 0;
    if (_AXUIElementGetWindow(win, &axWid) == kAXErrorSuccess && axWid != 0)
        return axWid == wid;
    CFTypeRef posRef = NULL;
    CGPoint pos = CGPointZero;
    if (AXUIElementCopyAttributeValue(win, kAXPositionAttribute, &posRef) == kAXErrorSuccess && posRef) {
        AXValueGetValue((AXValueRef)posRef, kAXValueCGPointType, &pos);
        CFRelease(posRef);
    }
    return fabs(pos.x - r.origin.x) <= 4 && fabs(pos.y - r.origin.y) <= 4;
}
static BOOL g_send_failed = NO;

// Gather-write a whole message in one syscall. A window frame used
// to go out as ~16 send()s (frame header, window header, shift
// header, band count, per-band table, per-band payload); with
// TCP_NODELAY each became its own segment through virtio-net and
// its own recv on the host io thread, delaying the next frame.
static BOOL writev_all(int fd, struct iovec *iov, int count) {
    while (count > 0) {
        ssize_t n = writev(fd, iov, count);
        if (n <= 0) { g_send_failed = YES; return NO; }
        while (n > 0 && count > 0) {
            if ((size_t)n >= iov[0].iov_len) {
                n -= (ssize_t)iov[0].iov_len;
                iov++;
                count--;
            } else {
                iov[0].iov_base = (uint8_t *)iov[0].iov_base + n;
                iov[0].iov_len -= (size_t)n;
                n = 0;
            }
        }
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
    struct iovec iov[2] = {
        {&hdr, sizeof(hdr)},
        {(void *)payload, size},
    };
    return writev_all(fd, iov, size > 0 && payload ? 2 : 1);
}

// Send one window frame, diffing rows against the previous frame of the
// same window: unchanged frames are dropped. Large frames are split
// into horizontal bands; each band diffs, updates the previous-frame
// buffer and zlib-compresses its changed row span in parallel
// (dispatch_apply), then all bands go out as one pixel_format=6
// message: uint32 band_count, per band {uint32 y, h, len, flags}
// (flags bit0 = raw, else zlib), then the band payloads concatenated.
// Serial crop+diff+prev-copy+compress on the sync thread capped
// scrolling at ~16 fps at density 1.65; the guest has 32 vCPUs, so
// banding is what makes 30 fps reachable. Small frames keep the
// single-span pixel_format=4/5 path.
static NSMutableDictionary<NSNumber *, NSData *> *g_prev_frames = nil;
static NSMutableDictionary<NSNumber *, NSArray<NSNumber *> *> *g_prev_dims = nil;
static double g_stat_proc_ms = 0;
static uint64_t g_stat_band_rle = 0, g_stat_band_zlib = 0, g_stat_band_raw = 0;
static uint64_t g_stat_band_lz4 = 0;
static uint64_t g_stat_identical = 0;
// Cumulative SCK dirty-rect diff limiting (see LsmWindowStream):
// frames where the row diff was restricted, and the rows it had
// to scan vs the full frame rows, so the host API can show
// whether dirty rects actually narrow the diff on this guest.
static uint64_t g_dirty_rect_seen_total = 0;
static uint64_t g_dirty_rect_full_total = 0;
static uint64_t g_dirty_rect_used_total = 0;
static uint64_t g_dirty_rect_rows_total = 0;
static uint64_t g_dirty_rect_frame_rows_total = 0;
static uint64_t g_stat_dirty_rows = 0, g_stat_frame_rows = 0;
static uint64_t g_stat_shifts = 0;
static double g_last_shift_at = 0; // mach seconds
static double g_last_exact_at = 0;
// Row similarity for scroll-shift: smooth-scroll animation renders
// at fractional offsets, so shifted rows are never byte-identical
// (antialiasing differs). Sample every 4th pixel; similar when
// under 2% differ by more than 24 in any channel. Rows accepted as
// similar keep the shifted pixels on both sides; an exact full
// frame follows once input stops (see sync_visible_windows), and
// drift beyond the threshold resends the row exact, so error is
// self-bounding.
static BOOL rows_similar(const uint8_t *a, const uint8_t *b, uint32_t w) {
    int bad = 0, total = 0;
    // Early exit: once bad samples alone exceed the 2% budget for
    // the whole row the verdict cannot recover. False shift
    // candidates and genuinely changed rows used to scan every
    // sampled pixel anyway (the shift search tries up to 384
    // candidates x 3 probe rows per frame).
    int budget = (int)((w + 3) / 4) / 50;
    for (uint32_t x = 0; x < w; x += 4) {
        const uint8_t *pa = a + x * 4, *pb = b + x * 4;
        int d0 = (int)pa[0] - pb[0]; if (d0 < 0) d0 = -d0;
        int d1 = (int)pa[1] - pb[1]; if (d1 < 0) d1 = -d1;
        int d2 = (int)pa[2] - pb[2]; if (d2 < 0) d2 = -d2;
        if (d0 > 24 || d1 > 24 || d2 > 24) {
            if (++bad > budget) return NO;
        }
        total++;
    }
    return bad * 50 < total;
}
static double g_stat_send_ms = 0;
static uint64_t g_frames_sent_total = 0;
static double g_last_frame_sent_at = 0; // mach seconds
// Consecutive processed frames dropped as identical. The stream
// idle throttle keys off this (plus recent sends) instead of
// input age alone: a fixed 25 ms gate whenever input was older
// than 0.5 s capped input-free animation (Safari rAF, video) at
// ~26 presented fps even though the stream delivered ~51
// complete frames/s and every frame changed.
static int g_identical_streak = 0;
static double g_last_stream_process_at = 0; // mach seconds
static double g_last_input_at = 0; // mach seconds, button/key/scroll/text
static BOOL stream_process_throttled(void) {
    double now = CACurrentMediaTime();
    return now - g_last_input_at > 0.5 &&
        now - g_last_stream_process_at < 0.025 &&
        g_identical_streak >= 3 &&
        now - g_last_frame_sent_at > 0.25;
}

typedef struct {
    uint32_t y, h, len, flags;
    uint8_t *data; // pooled per band index, reused next frame
} LsmBand;
// Per-band encode buffers reused across frames: malloc/free of
// several 0.3-2 MB buffers per frame showed up as madvise page
// return in profiles and churned the allocator against
// WindowServer. Sends are synchronous (writev) and frame sends
// never run concurrently, so a buffer is free again by the next
// frame; band indices are unique within a frame, so parallel
// band workers never share one.
static uint8_t *g_band_bufs[256] = {0};
static size_t g_band_caps[256] = {0};
static uint8_t *g_pack_bufs[256] = {0};
static size_t g_pack_caps[256] = {0};
static uint8_t *pooled_buffer(uint8_t **bufs, size_t *caps,
                              size_t idx, size_t need) {
    if (caps[idx] < need) {
        free(bufs[idx]);
        bufs[idx] = malloc(need);
        caps[idx] = need;
    }
    return bufs[idx];
}

// dirtyY1 > dirtyY0 restricts the row diff to [dirtyY0, dirtyY1)
// (SCK dirty rects, already unioned across coalesced frames and
// expanded by the caller). Rows outside are known unchanged, so
// prev/host retained rows there stay valid. dirtyY1 == 0 = full.
static BOOL send_window_frame_strided_ts(int fd, uint64_t wid, uint32_t w,
                                      uint32_t h, const uint8_t *pixels,
                                      size_t srcStride,
                                      uint64_t capturedUs,
                                      uint32_t dirtyY0, uint32_t dirtyY1) {
    if (!w || !h || !pixels) return YES;
    NSDate *procStart = [NSDate date];
    uint32_t stride = w * 4;
    if (!g_prev_frames) {
        g_prev_frames = [NSMutableDictionary dictionary];
        g_prev_dims = [NSMutableDictionary dictionary];
    }
    NSArray<NSNumber *> *dims = g_prev_dims[@(wid)];
    NSMutableData *prevBuf = (NSMutableData *)g_prev_frames[@(wid)];
    BOOL havePrev = prevBuf && dims &&
        dims[0].unsignedIntValue == w && dims[1].unsignedIntValue == h &&
        prevBuf.length == (size_t)stride * h;
    if (!havePrev) {
        prevBuf = [NSMutableData dataWithLength:(size_t)stride * h];
        g_prev_frames[@(wid)] = prevBuf;
        g_prev_dims[@(wid)] = @[@(w), @(h)];
    }
    uint8_t *prev = prevBuf.mutableBytes;
    size_t totalBytes = (size_t)stride * h;
    BOOL dirtyRestricted = havePrev && dirtyY1 > dirtyY0 && dirtyY0 < h;
    if (dirtyRestricted) {
        if (dirtyY1 > h) dirtyY1 = h;
        // A range covering (nearly) the whole frame buys nothing;
        // keep the shift search and full diff for scroll frames.
        if (dirtyY1 - dirtyY0 >= h - 16) {
            dirtyRestricted = NO;
            g_dirty_rect_full_total++;
        }
        else {
            g_dirty_rect_used_total++;
            g_dirty_rect_rows_total += dirtyY1 - dirtyY0;
            g_dirty_rect_frame_rows_total += h;
        }
    }
    // Scroll-shift encoding: during a scroll most rows are the
    // previous frame shifted vertically. Re-encoding them as RLE
    // cost ~25 MB/s on the link plus guest encode and host decode/
    // present copies every frame. Detect the shift, apply it to
    // prev (the host applies the same shift to its retained frame,
    // pixel_format=7), and let the normal band diff send only the
    // exposed/mismatched rows. A wrong detection is self-correcting:
    // rows that do not match after the shift are resent by the diff.
    int32_t shiftDy = 0;
    uint32_t shiftY = 0, shiftH = 0;
    // Shift search only around input/scroll momentum: input-free
    // animation (rAF, video) is not row translation, and the
    // up-to-378-candidate search burned encode time every frame
    // that WindowServer needed for the next complete frame.
    double nowMedia = CACurrentMediaTime();
    if (havePrev && !dirtyRestricted && totalBytes >= 256 * 1024 && h >= 200 &&
        (nowMedia - g_last_input_at < 1.0 ||
         nowMedia - g_last_shift_at < 1.0)) {
        uint32_t probe = h / 2;
        const uint8_t *probeRow = pixels + (size_t)probe * srcStride;
        // Only bother when the probe row actually changed.
        if (memcmp(probeRow, prev + (size_t)probe * stride, stride) != 0) {
            // Frame-to-frame shift reaches ~105 px at density 1.65
            // under 30 Hz scroll injection; search to 192 and score
            // three probe rows so a blank/sparse row cannot pick a
            // false small shift.
            int32_t found = 0;
            int bestScore = 0;
            uint32_t probes[3] = {h / 4, h / 2, (3 * h) / 4};
            for (int32_t d = 4; d <= 192; d++) {
                for (int sign = 0; sign < 2; sign++) {
                    int32_t cand = sign ? -d : d;
                    int score = 0;
                    for (int pi = 0; pi < 3; pi++) {
                        int32_t sy = (int32_t)probes[pi] + cand;
                        if (sy < 0 || sy >= (int32_t)h) continue;
                        if (rows_similar(
                                pixels + (size_t)probes[pi] * srcStride,
                                prev + (size_t)sy * stride, w))
                            score++;
                    }
                    if (score > bestScore) {
                        bestScore = score;
                        found = cand;
                        if (score == 3) break;
                    }
                }
                if (bestScore == 3) break;
            }
            if (bestScore < 2) found = 0;
            if (found) {
                // Changed-row bounds = shift region. Static chrome
                // above/below stays out; mismatches inside are resent.
                uint32_t y0 = 0;
                while (y0 < h && memcmp(pixels + (size_t)y0 * srcStride,
                                        prev + (size_t)y0 * stride,
                                        stride) == 0) y0++;
                uint32_t y1 = h;
                while (y1 > y0 &&
                       memcmp(pixels + (size_t)(y1 - 1) * srcStride,
                              prev + (size_t)(y1 - 1) * stride,
                              stride) == 0) y1--;
                int32_t ady = found > 0 ? found : -found;
                if (y1 > y0 + (uint32_t)(2 * ady + 32)) {
                    // Verify sampled rows match under the shift.
                    int match = 0, total = 0;
                    for (uint32_t y = y0 + ady; y + ady < y1; y += 16) {
                        int32_t sy = (int32_t)y + found;
                        if (sy < (int32_t)y0 || sy >= (int32_t)y1) continue;
                        total++;
                        if (rows_similar(pixels + (size_t)y * srcStride,
                                         prev + (size_t)sy * stride, w))
                            match++;
                    }
                    if (total >= 4 && match * 10 >= total * 9) {
                        // Apply to prev: rows [y0, y1) shift by -found
                        // (content up = rows move to smaller y).
                        if (found > 0)
                            memmove(prev + (size_t)y0 * stride,
                                    prev + (size_t)(y0 + found) * stride,
                                    (size_t)(y1 - y0 - found) * stride);
                        else
                            memmove(prev + (size_t)(y0 - found) * stride,
                                    prev + (size_t)y0 * stride,
                                    (size_t)(y1 - y0 + found) * stride);
                        shiftDy = found; g_stat_shifts++;
                        g_last_shift_at = CACurrentMediaTime();
                        shiftY = y0;
                        shiftH = y1 - y0;
                    }
                }
            }
        }
    }
    uint32_t bandCount = 1;
    // 4 bands, not 6: dispatch wakeups and per-band LZ4
    // dictionary resets cost more than the extra parallelism
    // saved on this oversubscribed guest (32 vCPUs).
    if (totalBytes >= 2 * 1024 * 1024 && h >= 192) bandCount = 4;
    else if (totalBytes >= 256 * 1024 && h >= 128) bandCount = 4;
    // Diagnostic: fewer bands = fewer dispatch wakeups per frame
    // competing with WindowServer (fps-bands1 / fps-bands2).
    if (lsm_trigger(@"fps-bands1")) bandCount = 1;
    else if (lsm_trigger(@"fps-bands2") && bandCount > 2) bandCount = 2;
    dispatch_queue_t encodeQueue = dispatch_get_global_queue(
        lsm_trigger(@"fps-qos-utility") ? QOS_CLASS_UTILITY
                                        : QOS_CLASS_USER_INITIATED, 0);
    // Encode/diff workers run at USER_INITIATED, not
    // USER_INTERACTIVE: WindowServer is the saturated thread
    // (~90% of a core) that decides the stream complete rate,
    // and interactive-QOS encode workers preempt it on this
    // oversubscribed guest. Encode has budget to spare.
    // Phase 1 (parallel): per-band changed row runs + prev update.
    // Runs, not one span per band: a text scroll's dirty union was
    // ~55-80% of the frame while only ~65% of those rows actually
    // changed, and the unchanged rows inside the span still cost
    // LZ4 encode, link bytes and host decode every frame. Gaps of
    // <=4 unchanged rows merge into the run (a band header + LZ4
    // restart costs more than 4 rows); larger gaps are not sent
    // and the host keeps its retained rows there.
    enum { kMaxRunsPerBand = 64 };
    typedef struct { uint32_t y, h; } LsmRun;
    // Heap state: blocks cannot capture C arrays by reference.
    typedef struct {
        LsmRun runs[4][kMaxRunsPerBand];
        uint32_t counts[4];
    } LsmRunState;
    LsmRunState *runState = calloc(1, sizeof(LsmRunState));
    dispatch_apply(bandCount, encodeQueue, ^(size_t bi) {
        uint32_t yStart = (uint32_t)((uint64_t)h * bi / bandCount);
        uint32_t yEnd = (uint32_t)((uint64_t)h * (bi + 1) / bandCount);
        if (!havePrev) {
            runState->runs[bi][0].y = yStart;
            runState->runs[bi][0].h = yEnd - yStart;
            runState->counts[bi] = 1;
            for (uint32_t y = yStart; y < yEnd; y++)
                memcpy(prev + (size_t)y * stride,
                       pixels + (size_t)y * srcStride, stride);
            return;
        }
        uint32_t n = 0;
        int32_t runStart = -1, lastChanged = -1;
        int32_t firstChanged = -1, lastChangedAll = -1;
        BOOL overflow = NO;
        for (uint32_t y = yStart; y < yEnd; y++) {
            if (dirtyRestricted && (y < dirtyY0 || y >= dirtyY1))
                continue; // SCK says unchanged; prev already matches
            BOOL changedRow;
            if (shiftDy && y >= shiftY && y < shiftY + shiftH)
                changedRow = !rows_similar(
                    pixels + (size_t)y * srcStride,
                    prev + (size_t)y * stride, w);
            else
                changedRow = memcmp(prev + (size_t)y * stride,
                    pixels + (size_t)y * srcStride, stride) != 0;
            if (!changedRow) continue;
            if (firstChanged < 0) firstChanged = (int32_t)y;
            lastChangedAll = (int32_t)y;
            if (runStart < 0) {
                runStart = (int32_t)y;
            } else if ((int32_t)y - lastChanged > 5) {
                // Gap of >4 unchanged rows: close the run.
                if (n < kMaxRunsPerBand) {
                    runState->runs[bi][n].y = (uint32_t)runStart;
                    runState->runs[bi][n].h = (uint32_t)(lastChanged + 1 - runStart);
                    n++;
                } else overflow = YES;
                runStart = (int32_t)y;
            }
            lastChanged = (int32_t)y;
        }
        if (runStart >= 0) {
            if (n < kMaxRunsPerBand && !overflow) {
                runState->runs[bi][n].y = (uint32_t)runStart;
                runState->runs[bi][n].h = (uint32_t)(lastChanged + 1 - runStart);
                n++;
            } else overflow = YES;
        }
        if (overflow) {
            // Too fragmented: one span run for the whole band.
            runState->runs[bi][0].y = (uint32_t)firstChanged;
            runState->runs[bi][0].h = (uint32_t)(lastChangedAll + 1 - firstChanged);
            n = 1;
        }
        runState->counts[bi] = n;
        // Copy only run rows into prev: unchanged rows already
        // match there (and on the host), and a full-frame prev
        // copy cost ~9 MB of memory traffic per frame.
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t y = runState->runs[bi][i].y;
                 y < runState->runs[bi][i].y + runState->runs[bi][i].h; y++)
                memcpy(prev + (size_t)y * stride,
                       pixels + (size_t)y * srcStride, stride);
    });
    // Flatten runs into the band list (sorted by y, gaps allowed;
    // the host presents each band into its retained frame).
    uint32_t totalRuns = 0;
    for (uint32_t i = 0; i < bandCount; i++) totalRuns += runState->counts[i];
    LsmBand *bands = calloc(MAX(totalRuns, 1), sizeof(LsmBand));
    {
        uint32_t at = 0;
        for (uint32_t i = 0; i < bandCount; i++)
            for (uint32_t j = 0; j < runState->counts[i]; j++) {
                bands[at].y = runState->runs[i][j].y;
                bands[at].h = runState->runs[i][j].h;
                at++;
            }
    }
    bandCount = totalRuns;
    free(runState);
    // Phase 2: pack + compress each (now contiguous) band. Parallel
    // for large spans; a scroll-shift frame's exposed rows are a
    // small span where dispatch_apply's wakeups cost more than the
    // encode, so those encode serially on the sync thread.
    void (^encodeBand)(size_t) = ^(size_t bi) {
        if (!bands[bi].h) return;
        uint32_t dy = bands[bi].y, dh = bands[bi].h;
        size_t spanBytes = (size_t)stride * dh;
        if (spanBytes >= 16 * 1024) {
            // LZ4 raw block first (flags bit2): for text/UI spans it
            // measured ~3.5x smaller than the RLE below (112-143 KB
            // vs ~500 KB on a 2.25 MB span; live RLE frames were
            // 0.9-1.25 MB, 23-53 MB/s over the slirp link) at a
            // fraction of the encode cost, and the host decodes it
            // faster than RLE too. Content LZ4 cannot shrink below
            // 60% (photo/video) falls through to RLE/zlib/raw.
            const uint8_t *srcPtr = pixels + (size_t)dy * srcStride;
            uint8_t *packedSrc = NULL;
            if (srcStride != stride) {
                packedSrc = pooled_buffer(g_pack_bufs, g_pack_caps, bi, spanBytes);
                for (uint32_t y = 0; y < dh; y++)
                    memcpy(packedSrc + (size_t)y * stride,
                           pixels + (size_t)(dy + y) * srcStride, stride);
                srcPtr = packedSrc;
            }
            size_t cap = spanBytes + spanBytes / 64 + 1024;
            uint8_t *comp = pooled_buffer(g_band_bufs, g_band_caps, bi, cap);
            size_t compLen = compression_encode_buffer(
                comp, cap, srcPtr, spanBytes, NULL,
                COMPRESSION_LZ4_RAW);
            if (compLen > 0 && compLen < spanBytes * 3 / 5) {
                bands[bi].data = comp;
                bands[bi].len = (uint32_t)compLen;
                bands[bi].flags = 4; // LZ4 raw block
                return;
            }
        }
        if (spanBytes >= 64 * 1024) {
            // Fast RLE first: UI frames are mostly flat runs (white
            // backgrounds, solid chrome) and zlib level 1 still cost
            // ~15 ms/band-set in this VM, capping scroll at ~23 fps.
            // RLE encode is a single pixel scan; if it does not beat
            // 60% of raw (photo/video content) fall through to zlib.
            // Format (flags bit1): records of {uint32 count,
            // uint32 pixel}; count==0xFFFFFFFF means literal:
            // {0xFFFFFFFF, uint32 n, n pixels}.
            {
                size_t cap = spanBytes / 2 + 4096;
                uint8_t *rle = pooled_buffer(g_band_bufs, g_band_caps, bi, cap);
                size_t out = 0;
                BOOL overflow = NO;
                const uint32_t *litStart = NULL;
                uint32_t litCount = 0;
                // Literal staging across rows is awkward with strided
                // rows; flush literals at row ends (runs may span
                // rows, literals may not -- decoder is a flat stream
                // either way).
                for (uint32_t y = 0; y < dh && !overflow; y++) {
                    const uint32_t *row = (const uint32_t *)
                        (pixels + (size_t)(dy + y) * srcStride);
                    uint32_t x = 0;
                    while (x < w) {
                        uint32_t px = row[x];
                        uint32_t run = 1;
                        while (x + run < w && row[x + run] == px) run++;
                        if (run >= 4) {
                            if (litCount) {
                                if (out + 8 + (size_t)litCount * 4 > cap) { overflow = YES; break; }
                                uint32_t hdr[2] = {0xFFFFFFFFu, litCount};
                                memcpy(rle + out, hdr, 8); out += 8;
                                memcpy(rle + out, litStart, (size_t)litCount * 4);
                                out += (size_t)litCount * 4;
                                litCount = 0;
                            }
                            if (out + 8 > cap) { overflow = YES; break; }
                            uint32_t rec[2] = {run, px};
                            memcpy(rle + out, rec, 8); out += 8;
                            x += run;
                        } else {
                            if (!litCount) litStart = row + x;
                            litCount += run;
                            x += run;
                        }
                    }
                    if (!overflow && litCount) {
                        if (out + 8 + (size_t)litCount * 4 > cap) overflow = YES;
                        else {
                            uint32_t hdr[2] = {0xFFFFFFFFu, litCount};
                            memcpy(rle + out, hdr, 8); out += 8;
                            memcpy(rle + out, litStart, (size_t)litCount * 4);
                            out += (size_t)litCount * 4;
                            litCount = 0;
                        }
                    }
                    // Early abort: if the RLE ratio so far cannot
                    // beat the 60% acceptance threshold, stop
                    // scanning and go straight to zlib instead of
                    // paying a full RLE pass plus a zlib pass.
                    if (!overflow && dh >= 32 && y >= dh / 4 &&
                        out > (size_t)(spanBytes * 0.6 *
                                       (double)(y + 1) / dh * 1.15))
                        overflow = YES;
                }
                if (!overflow && out < spanBytes * 3 / 5) {
                    bands[bi].data = rle;
                    bands[bi].len = (uint32_t)out;
                    bands[bi].flags = 2; // RLE
                    return;
                }
            }
            // Feed deflate row by row straight from the strided
            // source: packing a contiguous copy first cost another
            // full-span memcpy per band per frame.
            uLongf bound = compressBound((uLong)spanBytes);
            uint8_t *comp = pooled_buffer(g_band_bufs, g_band_caps, bi, bound);
            z_stream zs = {0};
            if (deflateInit(&zs, 1) == Z_OK) {
                zs.next_out = comp;
                zs.avail_out = (uInt)bound;
                int zrc = Z_OK;
                for (uint32_t y = 0; y < dh && zrc == Z_OK; y++) {
                    zs.next_in = (Bytef *)(pixels +
                        (size_t)(dy + y) * srcStride);
                    zs.avail_in = stride;
                    zrc = deflate(&zs, y + 1 == dh ? Z_FINISH : Z_NO_FLUSH);
                }
                size_t compLen = zs.total_out;
                deflateEnd(&zs);
                if ((zrc == Z_STREAM_END || zrc == Z_OK) &&
                    compLen < spanBytes * 3 / 4) {
                    bands[bi].data = comp;
                    bands[bi].len = (uint32_t)compLen;
                    bands[bi].flags = 0;
                    return;
                }
            }
        }
        uint8_t *packed = pooled_buffer(g_band_bufs, g_band_caps, bi, spanBytes);
        for (uint32_t y = 0; y < dh; y++)
            memcpy(packed + (size_t)y * stride,
                   pixels + (size_t)(dy + y) * srcStride, stride);
        bands[bi].data = packed;
        bands[bi].len = (uint32_t)spanBytes;
        bands[bi].flags = 1; // raw
    };
    {
        size_t dirtyBytes = 0;
        for (uint32_t i = 0; i < bandCount; i++)
            dirtyBytes += (size_t)stride * bands[i].h;
        if (dirtyBytes >= 512 * 1024)
            dispatch_apply(bandCount, encodeQueue, encodeBand);
        else
            for (uint32_t i = 0; i < bandCount; i++) encodeBand(i);
    }
    uint32_t changed = 0;
    uint32_t minY = h, maxY = 0;
    size_t payloadBytes = 4;
    for (uint32_t i = 0; i < bandCount; i++) {
        if (!bands[i].data) continue;
        changed++;
        if (bands[i].flags & 4) g_stat_band_lz4++;
        else if (bands[i].flags & 2) g_stat_band_rle++;
        else if (bands[i].flags & 1) g_stat_band_raw++;
        else g_stat_band_zlib++;
        if (bands[i].y < minY) minY = bands[i].y;
        if (bands[i].y + bands[i].h > maxY) maxY = bands[i].y + bands[i].h;
        payloadBytes += 16 + bands[i].len;
    }
    g_stat_proc_ms += -[procStart timeIntervalSinceNow] * 1000.0;
    {
        uint32_t sentRows = 0;
        for (uint32_t i = 0; i < bandCount; i++)
            if (bands[i].data) sentRows += bands[i].h;
        g_stat_dirty_rows += sentRows;
    }
    g_stat_frame_rows += h;
    if (!changed) { g_identical_streak++; g_stat_identical++; free(bands); return YES; } // identical frame
    NSDate *sendStart = [NSDate date];
    LsmWindowFrameHeader fh = {0};
    fh.window_id = wid; fh.width = w; fh.height = h; fh.stride = stride;
    fh.pixel_format = shiftDy ? 7 : 6;
    fh.dirty_x = 0; fh.dirty_y = minY; fh.dirty_w = w;
    fh.dirty_h = maxY - minY;
    // Format 7 payload: {int32 shift_dy, uint32 region_y,
    // uint32 region_h} then the format-6 band payload.
    size_t shiftBytes = shiftDy ? 12 : 0;
    fh.iosurface_id = (uint64_t)(payloadBytes + shiftBytes);
    // Capture time (not send time): the host drops frames that were
    // captured before a newer frame it already presented. Polling
    // captures finishing late otherwise reverted rows in the retained
    // frame and repeated text vertically.
    fh.timestamp_us = capturedUs ? capturedUs :
        (uint64_t)([NSDate date].timeIntervalSince1970 * 1000000.0);
    LsmFrameHeader hdr = {.magic = LSM_MAGIC,
        .version = LSM_PROTO_VERSION, .channel = 2, .type = 0x0103,
        .flags = 0, .seq = g_seq++,
        .payload_size = (uint32_t)(sizeof(fh) + payloadBytes + shiftBytes)};
    int32_t shiftHdr[3] = {shiftDy, (int32_t)shiftY, (int32_t)shiftH};
    uint32_t (*tables)[4] = malloc(sizeof(uint32_t[4]) * bandCount);
    struct iovec *iov = malloc(sizeof(struct iovec) * (4 + 2 * bandCount));
    int niov = 0;
    iov[niov++] = (struct iovec){&hdr, sizeof(hdr)};
    iov[niov++] = (struct iovec){&fh, sizeof(fh)};
    if (shiftDy)
        iov[niov++] = (struct iovec){shiftHdr, sizeof(shiftHdr)};
    iov[niov++] = (struct iovec){&changed, 4};
    uint32_t ti = 0;
    for (uint32_t i = 0; i < bandCount; i++) {
        if (!bands[i].data) continue;
        tables[ti][0] = bands[i].y; tables[ti][1] = bands[i].h;
        tables[ti][2] = bands[i].len; tables[ti][3] = bands[i].flags;
        iov[niov++] = (struct iovec){tables[ti], sizeof(tables[ti])};
        ti++;
    }
    for (uint32_t i = 0; i < bandCount; i++) {
        if (!bands[i].data) continue;
        iov[niov++] = (struct iovec){bands[i].data, bands[i].len};
    }
    BOOL ok = writev_all(fd, iov, niov);
    free(tables);
    free(iov);
    free(bands); // band data buffers are pooled, not freed
    g_stat_frames_sent++;
    g_frames_sent_total++;
    g_identical_streak = 0;
    g_last_frame_sent_at = CACurrentMediaTime();
    g_stat_bytes_sent += sizeof(fh) + payloadBytes + shiftBytes;
    g_stat_send_ms += -[sendStart timeIntervalSinceNow] * 1000.0;
    return ok;
}

static BOOL send_window_frame_strided(int fd, uint64_t wid, uint32_t w,
                                      uint32_t h, const uint8_t *pixels,
                                      size_t srcStride) {
    return send_window_frame_strided_ts(fd, wid, w, h, pixels, srcStride, 0, 0, 0);
}
static BOOL send_window_frame_ts(int fd, uint64_t wid, uint32_t w, uint32_t h,
                              const uint8_t *pixels, uint64_t capturedUs) {
    return send_window_frame_strided_ts(fd, wid, w, h, pixels,
                                        (size_t)w * 4, capturedUs, 0, 0);
}
static BOOL send_window_frame(int fd, uint64_t wid, uint32_t w, uint32_t h,
                              const uint8_t *pixels) {
    return send_window_frame_ts(fd, wid, w, h, pixels, 0);
}

static void inject_key_event(const LsmInputKeyEvent *ev) {
    if (ev->mac_keycode == 0xFF) return;
    if (ev->pressed) ensure_window_frontmost(ev->window_id);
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
    NSLog(@"[lsm-guest-agent] mouse button=%u pressed=%u clicks=%u at %d,%d",
          ev->button, ev->pressed, ev->clicks, ev->x, ev->y);
    // A click posted in the same instant as the raise still hit-tests
    // against the old stacking order and lands on the covering
    // window (measured 2026-12-09: covered TextEdit click stayed on
    // Calculator, the second press of a double-click got through).
    // Wait for WindowServer to apply the raise before posting.
    if (ev->pressed && ensure_window_frontmost(ev->window_id))
        usleep(80000);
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
    ensure_window_frontmost(ev->window_id);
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

// Bring a window to the front through Accessibility instead of a
// title-bar coordinate click: when another app's window covers the
// title bar in the guest (the normal case after opening several
// apps, which stack at the same guest position), the click lands on
// the covering window and focus never moves.
static BOOL ax_raise_window(uint64_t wid) {
    NSNumber *pidNum = g_window_pids[@(wid)];
    NSValue *value = g_window_bounds[@(wid)];
    if (!pidNum || !value) return NO;
    NSRect r = value.rectValue;
    // ok means a window-level AX operation landed on the matched
    // window. App-level frontmost/activate returning success is not
    // enough: when the app's main thread is parked (e.g. in the
    // WindowManager stages XPC, macOS 27 under hao) those still
    // report success while the window never comes forward, and
    // recording it as frontmost then suppressed every later retry.
    BOOL ok = NO;
    BOOL matched = NO;
    AXUIElementRef app = AXUIElementCreateApplication((pid_t)pidNum.intValue);
    if (app) {
        AXUIElementSetAttributeValue(app, kAXFrontmostAttribute,
                                     kCFBooleanTrue);
        CFTypeRef winsRef = NULL;
        AXError winsErr = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &winsRef);
        if (winsErr == kAXErrorSuccess && winsRef) {
            for (id wObj in (__bridge NSArray *)winsRef) {
                AXUIElementRef win = (__bridge AXUIElementRef)wObj;
                if (!ax_window_matches(win, wid, r)) continue;
                matched = YES;
                if (AXUIElementPerformAction(win, kAXRaiseAction) == kAXErrorSuccess)
                    ok = YES;
                if (AXUIElementSetAttributeValue(win, kAXMainAttribute,
                                                 kCFBooleanTrue) == kAXErrorSuccess)
                    ok = YES;
                if (AXUIElementSetAttributeValue(win, kAXFocusedAttribute,
                                                 kCFBooleanTrue) == kAXErrorSuccess)
                    ok = YES;
                break;
            }
            CFRelease(winsRef);
        } else {
            NSLog(@"[lsm-guest-agent] raise wid=%llu pid=%d windows err=%d",
                  wid, pidNum.intValue, (int)winsErr);
        }
        CFRelease(app);
    }
    NSRunningApplication *running =
        [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pidNum.intValue];
    [running activateWithOptions:NSApplicationActivateAllWindows];
    if (ok) g_frontmost_wid = wid;
    NSLog(@"[lsm-guest-agent] raise wid=%llu pid=%d ok=%d matched=%d",
          wid, pidNum.intValue, ok, matched);
    return ok;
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
    BOOL matched = NO;
    AXError winsErr = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &winsRef);
    if (winsErr == kAXErrorSuccess && winsRef) {
        NSArray *wins = (__bridge NSArray *)winsRef;
        for (id wObj in wins) {
            AXUIElementRef win = (__bridge AXUIElementRef)wObj;
            if (!ax_window_matches(win, wid, r)) continue;
            matched = YES;
            CFTypeRef btnRef = NULL;
            AXError btnErr = AXUIElementCopyAttributeValue(win, attr, &btnRef);
            if (btnErr == kAXErrorSuccess && btnRef) {
                AXError pressErr = AXUIElementPerformAction((AXUIElementRef)btnRef, kAXPressAction);
                done = pressErr == kAXErrorSuccess;
                if (!done)
                    NSLog(@"[lsm-guest-agent] ax button press wid=%llu attr=%@ err=%d",
                          wid, attr, (int)pressErr);
                CFRelease(btnRef);
            } else {
                NSLog(@"[lsm-guest-agent] ax button wid=%llu attr=%@ err=%d",
                      wid, attr, (int)btnErr);
            }
            break;
        }
        CFRelease(winsRef);
    }
    if (!done)
        NSLog(@"[lsm-guest-agent] ax button press failed wid=%llu pid=%d attr=%@ "
              @"winsErr=%d matched=%d", wid, pidNum.intValue, attr,
              (int)winsErr, matched);
    CFRelease(app);
    return done;
}

// Cmd+W / Cmd+M fallback for close/minimize when the AX button
// press fails. The old fallback clicked a guessed traffic-light
// coordinate (+16,+16), which misses windows whose buttons sit
// further in and are not even drawn until hover (macOS 27
// Calculator: AX close button at +18..+34, nothing visible in the
// captured frame). The keyboard shortcut needs the window raised
// first so it lands on the right app.
static void post_cmd_key(uint64_t wid, CGKeyCode key) {
    ax_raise_window(wid);
    usleep(80000);
    for (int down = 1; down >= 0; down--) {
        CGEventRef ev = CGEventCreateKeyboardEvent(NULL, key, down != 0);
        if (!ev) continue;
        CGEventSetFlags(ev, kCGEventFlagMaskCommand);
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
        usleep(30000);
    }
}

// Exit macOS full-screen Space for a window, if it is in one.
// Returns YES when the window was fullscreen and the exit was
// requested. AXFullScreen is a private-ish attribute name; use the
// literal string.
static BOOL ax_exit_fullscreen(uint64_t wid, NSRect r) {
    NSNumber *pidNum = g_window_pids[@(wid)];
    if (!pidNum) return NO;
    AXUIElementRef app = AXUIElementCreateApplication((pid_t)pidNum.intValue);
    if (!app) return NO;
    CFTypeRef winsRef = NULL;
    BOOL was = NO;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &winsRef) == kAXErrorSuccess && winsRef) {
        NSArray *wins = (__bridge NSArray *)winsRef;
        for (id wObj in wins) {
            AXUIElementRef win = (__bridge AXUIElementRef)wObj;
            if (!ax_window_matches(win, wid, r)) continue;
            CFTypeRef fsRef = NULL;
            if (AXUIElementCopyAttributeValue(win, CFSTR("AXFullScreen"), &fsRef) == kAXErrorSuccess && fsRef) {
                was = CFBooleanGetValue((CFBooleanRef)fsRef);
                CFRelease(fsRef);
            }
            if (was) {
                AXUIElementSetAttributeValue(win, CFSTR("AXFullScreen"), kCFBooleanFalse);
            }
            break;
        }
        CFRelease(winsRef);
    }
    CFRelease(app);
    return was;
}

// Set a window's position/size through Accessibility: title-bar drags
// fail when the window is mostly off-screen (drag start outside the
// display) and snap back under WindowServer constraints.
static BOOL ax_set_window_geometry(uint64_t wid, NSRect r, CGPoint pos, CGSize size, BOOL setSize) {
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
            if (!ax_window_matches(win, wid, r)) continue;
            // Position, size, position again: either single order
            // gets clamped by the visible frame in one direction.
            // Restoring a small window from fullscreen, position
            // first is clamped while still fullscreen-sized (back
            // at 125,30 instead of 203,73); growing to fullscreen
            // aspect, size first is clamped by the old position
            // (height 855 instead of 899 from y=73). Both measured
            // 2026-12-08. The second position set lands exact once
            // the size is final.
            AXValueRef posVal = AXValueCreate(kAXValueCGPointType, &pos);
            done = AXUIElementSetAttributeValue(win, kAXPositionAttribute, posVal) == kAXErrorSuccess;
            if (setSize) {
                AXValueRef sizeVal = AXValueCreate(kAXValueCGSizeType, &size);
                AXUIElementSetAttributeValue(win, kAXSizeAttribute, sizeVal);
                CFRelease(sizeVal);
                AXUIElementSetAttributeValue(win, kAXPositionAttribute, posVal);
            }
            CFRelease(posVal);
            break;
        }
        CFRelease(winsRef);
    }
    CFRelease(app);
    return done;
}

// A window minimized in macOS (Cmd+M, Dock, guest yellow button)
// vanishes from the on-screen CG list exactly like a closed one.
// AX still lists it with AXMinimized; match by title (stored title
// payload is "title\nbundle") or by size so the host can keep the
// rootless window + taskbar icon instead of destroying it.
static AXUIElementRef ax_find_minimized_window(uint64_t wid) {
    NSNumber *pidNum = g_window_pids[@(wid)];
    if (!pidNum) return NULL;
    NSString *stored = g_window_titles[@(wid)] ?: @"";
    NSString *wantTitle = [stored componentsSeparatedByString:@"\n"].firstObject ?: @"";
    NSRect r = g_window_bounds[@(wid)].rectValue;
    AXUIElementRef app = AXUIElementCreateApplication((pid_t)pidNum.intValue);
    if (!app) return NULL;
    AXUIElementRef found = NULL;
    CFTypeRef winsRef = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &winsRef) == kAXErrorSuccess && winsRef) {
        for (id wObj in (__bridge NSArray *)winsRef) {
            AXUIElementRef win = (__bridge AXUIElementRef)wObj;
            CFTypeRef minRef = NULL;
            BOOL minimized = NO;
            if (AXUIElementCopyAttributeValue(win, kAXMinimizedAttribute, &minRef) == kAXErrorSuccess && minRef) {
                minimized = CFBooleanGetValue((CFBooleanRef)minRef);
                CFRelease(minRef);
            }
            if (!minimized) continue;
            CFTypeRef titleRef = NULL;
            NSString *title = @"";
            if (AXUIElementCopyAttributeValue(win, kAXTitleAttribute, &titleRef) == kAXErrorSuccess && titleRef) {
                title = (__bridge NSString *)titleRef;
            }
            BOOL titleMatch = wantTitle.length > 0 && [title isEqualToString:wantTitle];
            BOOL sizeMatch = NO;
            CFTypeRef sizeRef = NULL;
            if (AXUIElementCopyAttributeValue(win, kAXSizeAttribute, &sizeRef) == kAXErrorSuccess && sizeRef) {
                CGSize sz = CGSizeZero;
                if (AXValueGetValue((AXValueRef)sizeRef, kAXValueCGSizeType, &sz))
                    sizeMatch = fabs(sz.width - r.size.width) <= 2 &&
                                fabs(sz.height - r.size.height) <= 2;
                CFRelease(sizeRef);
            }
            if (titleRef) CFRelease(titleRef);
            if (titleMatch || (wantTitle.length == 0 && sizeMatch)) {
                found = (AXUIElementRef)CFRetain(win);
                break;
            }
        }
        CFRelease(winsRef);
    }
    CFRelease(app);
    return found;
}
static BOOL ax_unminimize_window(uint64_t wid) {
    AXUIElementRef win = ax_find_minimized_window(wid);
    if (!win) return NO;
    BOOL ok = AXUIElementSetAttributeValue(win, kAXMinimizedAttribute,
                                           kCFBooleanFalse) == kAXErrorSuccess;
    // The minimized window's CG bounds are its Dock thumbnail rect;
    // without this the restored window reappears at the Dock
    // position, mostly off the guest display (measured 2026-12-08).
    // Set geometry on the same AX element: matching by current
    // bounds fails while the restore animation is running.
    NSValue *normal = g_normal_bounds[@(wid)];
    if (ok && normal) {
        usleep(600000);
        NSRect t = normal.rectValue;
        AXValueRef posVal = AXValueCreate(kAXValueCGPointType, &t.origin);
        AXUIElementSetAttributeValue(win, kAXPositionAttribute, posVal);
        CFRelease(posVal);
        AXValueRef sizeVal = AXValueCreate(kAXValueCGSizeType, &t.size);
        AXUIElementSetAttributeValue(win, kAXSizeAttribute, sizeVal);
        CFRelease(sizeVal);
    }
    CFRelease(win);
    NSNumber *pidNum = g_window_pids[@(wid)];
    if (pidNum) {
        NSRunningApplication *app =
            [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pidNum.intValue];
        [app activateWithOptions:NSApplicationActivateAllWindows];
    }
    return ok;
}

static void inject_window_action(const LsmWindowActionEvent *ev) {
    NSValue *value = g_window_bounds[@(ev->window_id)];
    NSLog(@"[lsm-guest-agent] window action %u wid=%llu arg=%d,%d,%d known=%d",
          ev->action, ev->window_id, ev->arg1, ev->arg2, ev->arg3, value != nil);
    if (!value) return;
    NSRect r = value.rectValue;
    if (ev->action == 3) { // focus: AX raise (title click fallback)
        if (!ax_raise_window(ev->window_id)) {
            CGPoint pt = CGPointMake(NSMidX(r), r.origin.y + 12);
            post_mouse(kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
            post_mouse(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
        }
    } else if (ev->action == 7) { // close
        if (!ax_press_window_button(ev->window_id, r, kAXCloseButtonAttribute))
            post_cmd_key(ev->window_id, 13); // Cmd+W
    } else if (ev->action == 4) { // minimize
        if (!ax_press_window_button(ev->window_id, r, kAXMinimizeButtonAttribute))
            post_cmd_key(ev->window_id, 46); // Cmd+M
    } else if (ev->action == 6 && ax_unminimize_window(ev->window_id)) {
        // Host taskbar click restored a guest-minimized window.
        NSLog(@"[lsm-guest-agent] unminimized wid=%llu", ev->window_id);
    } else if (ev->action == 5 || ev->action == 6) { // maximize/restore
        // Pressing the AX zoom button enters macOS full-screen Space
        // (measured Tahoe 2026-12-08: window moved off-screen to a
        // separate Space, rootless stream froze), which is not what
        // the host green button should do. Maximize by setting the
        // window geometry to the guest display bounds instead, and
        // remember the previous bounds for restore. The host side
        // toggles host fullscreen and scales the frame, so together
        // the window fills a 4K host monitor.
        if (ax_exit_fullscreen(ev->window_id, r)) {
            // Leaving the full-screen Space takes a moment; geometry
            // set during the transition is discarded (measured).
            NSLog(@"[lsm-guest-agent] maximize wid=%llu exited guest fullscreen", ev->window_id);
            usleep(1200000);
        }
        if (!g_zoom_restore_bounds) g_zoom_restore_bounds = [NSMutableDictionary dictionary];
        // Host fullscreen/maximized modes (arg3): 1 = resize to the
        // largest rectangle of host aspect (arg1/arg2 = host client
        // size) fitting the guest visible frame, so the host fit
        // fills its client with no letterbox and no stretch -- a
        // plain display-bounds maximize is clamped to 1848x898
        // (aspect 2.06) and letterboxed ~14% on a 16:9 monitor
        // (measured 2026-12-08). 2 = restore only. The first ensure
        // saves the pre-fullscreen bounds; later ensures (maximized
        // -> fullscreen aspect change) keep that original restore.
        if (ev->arg3 == 1 && ev->arg1 > 0 && ev->arg2 > 0) {
            CGRect disp0 = CGDisplayBounds(CGMainDisplayID());
            NSRect vf = NSMakeRect(disp0.origin.x, disp0.origin.y + 30,
                                   disp0.size.width, disp0.size.height - 30);
            NSScreen *screen = [NSScreen mainScreen];
            if (screen) {
                NSRect sf = screen.frame, sv = screen.visibleFrame;
                if (sv.size.width > 200 && sv.size.height > 200)
                    vf = NSMakeRect(disp0.origin.x + (sv.origin.x - sf.origin.x),
                        disp0.origin.y + (sf.size.height - (sv.origin.y - sf.origin.y) - sv.size.height),
                        sv.size.width, sv.size.height);
            }
            double aspect = (double)ev->arg1 / (double)ev->arg2;
            double tw = fmin(vf.size.width, vf.size.height * aspect);
            double th = tw / aspect;
            NSRect target = NSMakeRect(
                vf.origin.x + (vf.size.width - tw) / 2.0,
                vf.origin.y + (vf.size.height - th) / 2.0,
                floor(tw), floor(th));
            BOOL already = fabs(r.origin.x - target.origin.x) <= 2 &&
                           fabs(r.origin.y - target.origin.y) <= 2 &&
                           fabs(r.size.width - target.size.width) <= 2 &&
                           fabs(r.size.height - target.size.height) <= 2;
            BOOL ok = YES;
            if (!already) {
                BOOL savedHere = NO;
                if (!g_zoom_restore_bounds[@(ev->window_id)]) {
                    g_zoom_restore_bounds[@(ev->window_id)] =
                        [NSValue valueWithRect:r];
                    savedHere = YES;
                }
                ok = ax_set_window_geometry(ev->window_id, r,
                                            target.origin, target.size, YES);
                if (!ok && savedHere)
                    [g_zoom_restore_bounds removeObjectForKey:@(ev->window_id)];
            }
            NSLog(@"[lsm-guest-agent] maximize-aspect wid=%llu host=%dx%d target=%.0fx%.0f at=%.0f,%.0f already=%d ok=%d",
                  ev->window_id, ev->arg1, ev->arg2, target.size.width,
                  target.size.height, target.origin.x, target.origin.y,
                  already, ok);
        } else if (ev->arg3 == 2) {
            NSValue *restore = g_zoom_restore_bounds[@(ev->window_id)];
            BOOL ok = NO;
            if (restore) {
                NSRect t = restore.rectValue;
                ok = ax_set_window_geometry(ev->window_id, r,
                                            t.origin, t.size, YES);
                if (ok) [g_zoom_restore_bounds removeObjectForKey:@(ev->window_id)];
            }
            NSLog(@"[lsm-guest-agent] maximize-restore wid=%llu had=%d ok=%d",
                  ev->window_id, restore != nil, ok);
        } else {
        CGRect disp = CGDisplayBounds(CGMainDisplayID());
        BOOL atMax = fabs(r.origin.x - disp.origin.x) <= 2 &&
                     fabs(r.origin.y - disp.origin.y) <= 2 &&
                     fabs(r.size.width - disp.size.width) <= 2 &&
                     fabs(r.size.height - disp.size.height) <= 2;
        NSValue *restore = g_zoom_restore_bounds[@(ev->window_id)];
        BOOL ok = NO;
        // Toggle on the saved restore bounds, not atMax: macOS clamps
        // the maximized height to the visible frame (menu bar + Dock),
        // so the window never equals the full display bounds and an
        // atMax check would maximize forever (measured 1848x898 at
        // y=30 on a 1848x1019 display).
        if (restore) {
            NSRect t = restore.rectValue;
            ok = ax_set_window_geometry(ev->window_id, r, t.origin, t.size, YES);
            if (ok) [g_zoom_restore_bounds removeObjectForKey:@(ev->window_id)];
        } else {
            g_zoom_restore_bounds[@(ev->window_id)] = [NSValue valueWithRect:r];
            ok = ax_set_window_geometry(ev->window_id, r, disp.origin, disp.size, YES);
            if (!ok) [g_zoom_restore_bounds removeObjectForKey:@(ev->window_id)];
        }
        NSLog(@"[lsm-guest-agent] maximize wid=%llu atMax=%d ok=%d",
              ev->window_id, atMax, ok);
        if (!ok && !atMax) {
            // Last resort: Option-click zoom (maximize, not fullscreen).
            CGPoint pt = CGPointMake(r.origin.x + 56, r.origin.y + 16);
            CGEventRef down = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, pt, kCGMouseButtonLeft);
            CGEventRef up = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
            if (down && up) {
                CGEventSetFlags(down, kCGEventFlagMaskAlternate);
                CGEventSetFlags(up, kCGEventFlagMaskAlternate);
                CGEventPost(kCGHIDEventTap, down);
                CGEventPost(kCGHIDEventTap, up);
            }
            if (down) CFRelease(down);
            if (up) CFRelease(up);
        }
        }
    } else if (ev->action == 1) { // move to (arg1, arg2)
        CGRect disp = CGDisplayBounds(CGMainDisplayID());
        int32_t mx = ev->arg1, my = ev->arg2;
        int32_t maxX = (int32_t)(disp.origin.x + disp.size.width) - 100;
        int32_t maxY = (int32_t)(disp.origin.y + disp.size.height) - 60;
        if (mx > maxX) mx = maxX;
        if (my > maxY) my = maxY;
        if (mx < (int32_t)disp.origin.x - (int32_t)r.size.width + 100)
            mx = (int32_t)disp.origin.x - (int32_t)r.size.width + 100;
        if (my < (int32_t)disp.origin.y + 25) my = (int32_t)disp.origin.y + 25;
        BOOL axOk = ax_set_window_geometry(ev->window_id, r,
                                   CGPointMake(mx, my), r.size, NO);
        NSLog(@"[lsm-guest-agent] ax move wid=%llu -> %d,%d ok=%d",
              ev->window_id, ev->arg1, ev->arg2, axOk);
        if (axOk) return;
        // Fallback: drag the title bar.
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
        if (ax_set_window_geometry(ev->window_id, r, r.origin,
                                   CGSizeMake(ev->arg1, ev->arg2), YES)) return;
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
        // Child sheets/popovers are separate rootless windows;
        // never bake them into the parent capture (double popup).
        if ([cfg respondsToSelector:@selector(setIncludeChildWindows:)])
            [cfg setValue:@NO forKey:@"includeChildWindows"];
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
static void lsm_apply_capture_variants(SCStreamConfiguration *cfg, float density) {
    if (@available(macOS 14.0, *)) {
        if (lsm_trigger(@"fps-srgb") &&
            [cfg respondsToSelector:@selector(setColorSpace:)]) {
            CGColorSpaceRef cs =
                CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (cs) {
                [cfg setValue:(__bridge id)cs forKey:@"colorSpace"];
                CGColorSpaceRelease(cs);
            }
        }
        // SCStreamConfigurationCaptureResolution:
        // automatic=0, best=1, nominal=2 (macOS 14+). Nominal
        // skips an extra replayd scaling stage and measured
        // presented 57.0-58.0 -> 58.7-59.1 fps at density 1.0
        // (2026-12-08), but only there: at density != 1 the
        // nominal backing is smaller than the density-scaled
        // cfg size, and with scalesToFit off the window content
        // occupied only the top-left of the frame with white
        // padding right/bottom (App Store at density 1.798,
        // user report 2026-12-08). Above/below density 1 use
        // best, which scales the content to the cfg size.
        // fps-capres-best / fps-capres-auto / fps-capres-nominal
        // force a mode for A/B.
        if ([cfg respondsToSelector:@selector(setCaptureResolution:)]) {
            if (lsm_trigger(@"fps-capres-best"))
                [cfg setValue:@1 forKey:@"captureResolution"];
            else if (lsm_trigger(@"fps-capres-auto"))
                [cfg setValue:@0 forKey:@"captureResolution"];
            else if (lsm_trigger(@"fps-capres-nominal") ||
                     fabsf(density - 1.0f) < 0.01f)
                [cfg setValue:@2 forKey:@"captureResolution"];
            else
                [cfg setValue:@1 forKey:@"captureResolution"];
        }
        // Child windows (sheets, popovers, dialogs) are shared as
        // their own rootless windows, so they must not also be
        // composited into the parent window's per-window capture:
        // with includeChildWindows on, an Xcode template sheet
        // appeared baked into the parent and again as its own
        // host window, and the two copies separated whenever the
        // host windows were placed/moved independently (user
        // report 2026-12-08). The sheet itself is layer 0, so
        // layer filtering cannot separate it; excluding child
        // windows from the parent capture is the separation.
        if ([cfg respondsToSelector:@selector(setIncludeChildWindows:)])
            [cfg setValue:@NO forKey:@"includeChildWindows"];
    }
}
// Continuous SCStream capture for the focused window: screenshot polling
// costs ~180 ms/frame in this VM (~5 fps, visibly choppy), while a stream
// delivers composited frames at display rate. Latest frame wins; the
// sync loop sends it when dirty. Unfocused windows keep polling.
@interface LsmWindowStream : NSObject <SCStreamOutput, SCStreamDelegate>
@property (nonatomic) uint64_t wid;
@property (nonatomic) float density;
@property (nonatomic) CGSize size;
@property (nonatomic, strong) SCStream *stream;
@property (nonatomic) CGRect sourceRect; // display points covered by stream
@property (nonatomic) CVPixelBufferRef latestBuffer; // retained, no copy
@property (nonatomic) uint32_t frameW;
@property (nonatomic) uint32_t frameH;
@property (nonatomic) BOOL dirty;
@property (nonatomic) BOOL failed;
@property (nonatomic) BOOL highRate;
@property (nonatomic) uint64_t frameCount;      // complete frames
@property (nonatomic) uint64_t idleCount;       // idle/blank callbacks
@property (nonatomic) uint64_t coalescedCount;  // complete frames overwritten before processing
@property (nonatomic, strong) NSDate *startedAt;
@property (nonatomic, strong) NSDate *lastCallbackAt;
@property (nonatomic, strong) NSDate *lastCompleteAt;
@property (nonatomic, strong) NSDate *lastResizeAt;
@property (nonatomic) double lastProcessAt; // mach seconds, unfocused gate
@property (nonatomic) int identicalStreak;  // processed frames dropped identical
@property (nonatomic) int rateHz;           // configured minimumFrameInterval rate
@property (nonatomic) CGRect dirtyUnion;     // union of SCK dirty rects since last process
@property (nonatomic) BOOL dirtyUnionValid;  // NO = diff the whole frame
@end
@implementation LsmWindowStream
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb
        ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    // Only complete frames carry a valid image. Idle/blank callbacks
    // (nothing changed) must not overwrite the latest frame, and a
    // stream that stops calling back entirely is dead: the sync loop
    // checks lastCallbackAt and falls back to polling instead of
    // freezing on the last streamed frame forever.
    @synchronized (self) { self.lastCallbackAt = [NSDate date]; }
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        NSDictionary *att = (__bridge NSDictionary *)
            CFArrayGetValueAtIndex(attachments, 0);
        NSNumber *status = att[SCStreamFrameInfoStatus];
        if (status && status.integerValue != SCFrameStatusComplete) {
            @synchronized (self) { self.idleCount++; }
            return;
        }
    }
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    // SCK dirty rects for this frame. They describe change vs the
    // previously *delivered* frame, while our diff base is the
    // last *processed* frame; when frames coalesce, the union
    // across every skipped frame is what bounds the diff, so
    // merge into the stored union instead of replacing it. Any
    // parse failure invalidates the union (full diff, safe).
    CGRect frameDirty = CGRectNull;
    BOOL frameDirtyOk = NO;
    if (attachments && CFArrayGetCount(attachments) > 0) {
        NSDictionary *att = (__bridge NSDictionary *)
            CFArrayGetValueAtIndex(attachments, 0);
        id rects = att[SCStreamFrameInfoDirtyRects];
        if ([rects isKindOfClass:[NSArray class]] &&
            [rects count] > 0) {
            frameDirtyOk = YES;
            for (id item in rects) {
                CGRect r = CGRectNull;
                if ([item isKindOfClass:[NSDictionary class]]) {
                    if (!CGRectMakeWithDictionaryRepresentation(
                            (__bridge CFDictionaryRef)item, &r))
                        frameDirtyOk = NO;
                } else if ([item isKindOfClass:[NSValue class]]) {
                    r = [item rectValue];
                } else frameDirtyOk = NO;
                if (frameDirtyOk && !CGRectIsEmpty(r))
                    frameDirty = CGRectIsNull(frameDirty)
                        ? r : CGRectUnion(frameDirty, r);
            }
            if (CGRectIsNull(frameDirty)) frameDirtyOk = NO;
        }
    }
    // Retain the pixel buffer instead of copying the whole display
    // frame (22 MB at 4K backing) on every callback; the sync loop
    // crops windows straight out of it under the lock.
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    if (w == 0 || h == 0) return;
    if (frameDirtyOk) {
        g_dirty_rect_seen_total++;
        static int dirtyLogCount = 0;
        if (dirtyLogCount < 5) {
            dirtyLogCount++;
            NSLog(@"[lsm-guest-agent] dirty rect sample wid=%llu frame=%zux%zu size=%.0fx%.0f density=%.2f union=%@",
                  self.wid, w, h, self.size.width, self.size.height,
                  self.density,
                  NSStringFromRect(NSRectFromCGRect(frameDirty)));
        }
    }
    CVPixelBufferRetain(pb);
    @synchronized (self) {
        BOOL wasDirty = self.dirty;
        if (wasDirty) self.coalescedCount++;
        if (self.latestBuffer) CVPixelBufferRelease(self.latestBuffer);
        self.latestBuffer = pb;
        self.frameW = (uint32_t)w;
        self.frameH = (uint32_t)h; self.dirty = YES; self.frameCount++;
        self.lastCompleteAt = [NSDate date];
        if (!frameDirtyOk) {
            self.dirtyUnionValid = NO;
        } else if (self.dirtyUnionValid) {
            self.dirtyUnion = CGRectUnion(self.dirtyUnion, frameDirty);
        } else if (!wasDirty) {
            // First frame after a process: union starts fresh.
            // dirtyUnionValid==NO with a frame already pending
            // means an earlier frame in this batch had no rects,
            // so stay invalid (full diff) for this batch.
            self.dirtyUnion = frameDirty;
            self.dirtyUnionValid = YES;
        }
    }
    lsm_wake_sync_loop();
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    NSLog(@"[lsm-guest-agent] display stream stopped error=%@", error);
    self.failed = YES;
}
@end
static LsmWindowStream *g_focus_stream = nil;
static NSDate *g_stream_last_fail = nil;
static void ensure_focus_stream(uint64_t wid, CGRect rect, float density) {
    (void)wid;
    if (@available(macOS 14.0, *)) {
        // One display stream feeds every window by cropping; per-window
        // streams delivered no frames on this guest, and screenshot
        // polling costs ~180 ms/frame. The stream covers only the
        // union of visible windows (sourceRect): streaming the whole
        // 4K-backed display is composited by WindowServer regardless.
        (void)rect;
        if (g_focus_stream && fabsf(g_focus_stream.density - density) < 0.01f &&
            !g_focus_stream.failed)
            return;
        if (g_stream_last_fail && [g_stream_last_fail timeIntervalSinceNow] > -2.0 &&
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
        // NOTE: sourceRect-limited streams went silent after ~25
        // frames on this guest (idle callbacks stop), so the stream
        // stays full-display; the retained pixel buffer removed the
        // per-callback full-frame copy that made that expensive.
        CGRect src = CGRectMake(0, 0, display.width, display.height);
        LsmWindowStream *ws = [LsmWindowStream new];
        ws.wid = 0; ws.density = density; ws.sourceRect = src;
        ws.size = src.size;
        // Exclude Notification Center / widgets from the stream:
        // the animated Weather widget redraws constantly (53% CPU,
        // complete stream frames ~45/s at idle), forcing WindowServer
        // to composite+scale the full 1.65x display and starving the
        // focused app's scroll rendering. Banners/widgets are never
        // shown rootless; the crop only needs app windows.
        NSMutableArray *excluded = [NSMutableArray array];
        for (id app in content.applications) {
            NSString *bid = [app bundleIdentifier].lowercaseString ?: @"";
            // Dock / Control Center are never rootless windows
            // either (owner-filtered in enumeration, transient
            // surfaces capture per-window); excluding them keeps
            // WindowServer from compositing their animated surfaces
            // into every streamed frame. Exact IDs only: a substring
            // match could exclude a real app window from the crop.
            if ([bid containsString:@"notificationcenter"] ||
                [bid containsString:@"widget"] ||
                [bid isEqualToString:@"com.apple.dock"] ||
                [bid isEqualToString:@"com.apple.controlcenter"])
                [excluded addObject:app];
        }
        if (excluded.count)
            NSLog(@"[lsm-guest-agent] display stream excluding %lu widget/notification apps",
                  (unsigned long)excluded.count);
        SCContentFilter *filter = [[SCContentFilter alloc]
            initWithDisplay:display excludingApplications:excluded exceptingWindows:@[]];
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = (size_t)MAX(1, lround(src.size.width * density));
        cfg.height = (size_t)MAX(1, lround(src.size.height * density));
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.showsCursor = NO;
        cfg.scalesToFit = YES;
        // 240 Hz minimum interval + queueDepth 6: with the guest
        // display at 240 Hz (guest_refresh_rate), a 120 Hz interval
        // quantizes SCK delivery below what WindowServer produces
        // (measured presented rAF 45.3 -> 46.9-48.4 fps, Wayland
        // density 1.0); a 3-deep pool lets WindowServer stall on
        // the buffer the agent is encoding. Latest frame still
        // wins in the callback.
        cfg.minimumFrameInterval = CMTimeMake(1, lsm_focused_rate_hz());
        cfg.queueDepth = lsm_trigger(@"fps-queue3") ? 3
            : lsm_trigger(@"fps-queue10") ? 10 : 6;
        lsm_apply_capture_variants(cfg, density);
        if ([cfg respondsToSelector:@selector(setShouldBeOpaque:)])
            [cfg setValue:@YES forKey:@"shouldBeOpaque"];
        if ([cfg respondsToSelector:@selector(setIgnoreShadowsDisplay:)])
            [cfg setValue:@YES forKey:@"ignoreShadowsDisplay"];
        if ([cfg respondsToSelector:@selector(setCapturesAudio:)])
            [cfg setValue:@NO forKey:@"capturesAudio"];
        SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                              configuration:cfg delegate:ws];
        NSError *err = nil;
        if (![stream addStreamOutput:ws type:SCStreamOutputTypeScreen
                  sampleHandlerQueue:dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0)
                               error:&err])
            return;
        ws.stream = stream; ws.startedAt = [NSDate date];
        NSLog(@"[lsm-guest-agent] display stream density=%.2f size=%zux%zu",
              density, cfg.width, cfg.height);
        g_focus_stream = ws;
        [stream startCaptureWithCompletionHandler:^(NSError *e) {
            NSLog(@"[lsm-guest-agent] display stream start error=%@", e);
            if (e) { ws.failed = YES; g_stream_last_fail = [NSDate date]; }
        }];
    }
}

// Per-window streams are the primary capture path (measured on
// Tahoe 2026-12-08: desktop-independent window stream delivered
// 273 complete frames in 6 s during scroll at density 1.65, no
// private-window-picker dialog). Each normal window is shared
// individually; the full-display stream remains only as a fallback
// for a focused window whose per-window stream failed or never
// produced a frame. Transient surfaces keep per-window polling.
static NSMutableDictionary<NSNumber *, LsmWindowStream *> *g_window_streams = nil;
static NSMutableDictionary<NSNumber *, NSDate *> *g_window_stream_fail = nil;
static NSMutableDictionary<NSNumber *, NSDate *> *g_window_stream_first_try = nil;
static void stop_window_stream(NSNumber *key) {
    LsmWindowStream *ws = g_window_streams[key];
    if (ws.stream) [ws.stream stopCaptureWithCompletionHandler:nil];
    [g_window_streams removeObjectForKey:key];
}
static void ensure_window_streams(NSArray<NSDictionary *> *queue, float density, uint64_t focusedWid) {
    if (@available(macOS 14.0, *)) {
        if (!g_window_streams) g_window_streams = [NSMutableDictionary dictionary];
        if (!g_window_stream_fail) g_window_stream_fail = [NSMutableDictionary dictionary];
        if (!g_window_stream_first_try) g_window_stream_first_try = [NSMutableDictionary dictionary];
        NSMutableSet<NSNumber *> *wanted = [NSMutableSet set];
        NSUInteger started = 0;
        for (NSDictionary *job in queue) {
            if ([job[@"layer"] intValue] != 0) continue;
            if (wanted.count >= 8) break;
            NSNumber *key = job[@"wid"];
            [wanted addObject:key];
            if (lsm_trigger(@"fps-focused-only") &&
                key.unsignedLongLongValue != focusedWid) {
                stop_window_stream(key);
                continue;
            }
            CGRect rect = [job[@"rect"] rectValue];
            LsmWindowStream *ws = g_window_streams[key];
            if (ws && !ws.failed) {
                BOOL sizeChanged =
                    fabs(ws.size.width - rect.size.width) > 2.0 ||
                    fabs(ws.size.height - rect.size.height) > 2.0;
                BOOL densityChanged = fabsf(ws.density - density) > 0.01f;
                BOOL wantHigh = key.unsignedLongLongValue == focusedWid;
                // Watchdog: per-window streams on this guest die
                // silently (no didStopWithError, callbacks just
                // stop; measured 2026-12-08 both windows frozen
                // while the display fallback carried ~50/s).
                // SCK delivers complete/idle callbacks at the
                // interval rate even for static windows, so a
                // long callback silence is death, not idle.
                // Recreate instead of updateConfiguration: the
                // adaptive-rate updateConfiguration calls (rate
                // and density changes) preceded every observed
                // silent death, and a fresh stream is the only
                // state known to deliver. Rates are therefore
                // fixed at creation (focused 120 Hz, unfocused
                // 10 Hz); identical-frame cost is bounded by
                // the process gates, not by reconfiguring SCK.
                NSDate *lastCb = nil;
                @synchronized (ws) { lastCb = ws.lastCallbackAt; }
                double cbAge = lastCb
                    ? -[lastCb timeIntervalSinceNow] : 1e9;
                double startedAge = ws.startedAt
                    ? -[ws.startedAt timeIntervalSinceNow] : 0;
                BOOL dead = startedAge > 4.0 &&
                    cbAge > (wantHigh ? 2.5 : 15.0);
                BOOL configChanged = sizeChanged || densityChanged ||
                    ws.highRate != wantHigh;
                if (!dead && !configChanged) continue;
                if (configChanged && !dead &&
                    ws.lastResizeAt &&
                    [ws.lastResizeAt timeIntervalSinceNow] > -0.3)
                    continue; // debounce resize drags
                NSLog(@"[lsm-guest-agent] window stream wid=%llu %@ "
                      "(cb_age=%.1fs size=%d density=%d high=%d); recreating",
                      ws.wid, dead ? @"dead" : @"reconfigured",
                      cbAge, sizeChanged, densityChanged,
                      ws.highRate != wantHigh);
                stop_window_stream(key);
                // Backoff via the fail gate below (10 s window):
                // death waits ~5 s before recreation, a config
                // change only the 0.3 s debounce.
                g_window_stream_fail[key] = [NSDate
                    dateWithTimeIntervalSinceNow:dead ? -5.0 : -9.7];
                [g_prev_frames removeObjectForKey:key];
                [g_prev_dims removeObjectForKey:key];
                ws = nil;
            }
            if (ws && ws.failed) {
                stop_window_stream(key);
                g_window_stream_fail[key] = [NSDate date];
            }
            if (!g_window_stream_first_try[key])
                g_window_stream_first_try[key] = [NSDate date];
            NSDate *failAt = g_window_stream_fail[key];
            if (failAt && [failAt timeIntervalSinceNow] > -10.0) continue;
            if (started >= 2) continue; // stagger stream creation
            // Resolve the SCWindow. getShareableContent is the only
            // route; it is called only for a window without a stream.
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block SCShareableContent *content = nil;
            [SCShareableContent getShareableContentWithCompletionHandler:
                ^(SCShareableContent *c, NSError *e) {
                    content = c; dispatch_semaphore_signal(sem); }];
            if (dispatch_semaphore_wait(sem,
                    dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)) != 0 ||
                !content)
                continue;
            id target = nil;
            for (id win in content.windows)
                if ([win windowID] == key.unsignedLongLongValue) { target = win; break; }
            if (!target) continue;
            LsmWindowStream *nws = [LsmWindowStream new];
            nws.wid = key.unsignedLongLongValue;
            nws.density = density; nws.size = rect.size;
            nws.highRate = key.unsignedLongLongValue == focusedWid;
            // Unfocused streams at 1 Hz by default: every
            // unfocused complete frame costs WindowServer a
            // composite that directly subtracts from the focused
            // window's supply. Measured 2026-12-08 (673x439 rAF,
            // Wayland density 1.0, one unfocused window):
            // unfocused 10 Hz -> presented 50.1, 5 Hz -> 54.5,
            // 2 Hz -> 56.7, focused-only -> 57.7-58.0. 1 Hz
            // keeps unfocused windows visibly alive while
            // returning most of the focused rate. Diagnostic
            // triggers fps-unfocused2 / 5 / 10 restore the
            // higher rates.
            nws.rateHz = nws.highRate ? lsm_focused_rate_hz()
                : (lsm_trigger(@"fps-unfocused10") ? 10
                   : lsm_trigger(@"fps-unfocused5") ? 5
                   : lsm_trigger(@"fps-unfocused2") ? 2 : 1);
            nws.sourceRect = CGRectMake(0, 0, rect.size.width, rect.size.height);
            SCContentFilter *filter = [[SCContentFilter alloc]
                initWithDesktopIndependentWindow:target];
            SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
            cfg.width = (size_t)MAX(1, lround(rect.size.width * density));
            cfg.height = (size_t)MAX(1, lround(rect.size.height * density));
            cfg.pixelFormat = kCVPixelFormatType_32BGRA;
            cfg.showsCursor = NO;
            cfg.scalesToFit = YES;
            // fps-unfocused-half: unfocused composite every 2 s
            // instead of 1 s, returning WindowServer time to the
            // focused window while staying visibly alive.
            cfg.minimumFrameInterval =
                (!nws.highRate && lsm_trigger(@"fps-unfocused-half"))
                    ? CMTimeMake(2, 1) : CMTimeMake(1, nws.rateHz);
            cfg.queueDepth = !nws.highRate ? 3
                : lsm_trigger(@"fps-queue3") ? 3
                : lsm_trigger(@"fps-queue10") ? 10 : 6;
            lsm_apply_capture_variants(cfg, density);
            // Normal windows are opaque apart from the rounded
            // corners, which the host masks itself; opaque capture
            // lets WindowServer skip alpha blending for the stream.
            if ([cfg respondsToSelector:@selector(setShouldBeOpaque:)])
                [cfg setValue:@YES forKey:@"shouldBeOpaque"];
            if ([cfg respondsToSelector:@selector(setCapturesAudio:)])
                [cfg setValue:@NO forKey:@"capturesAudio"];
            if ([cfg respondsToSelector:@selector(setIgnoreShadowsDisplay:)])
                [cfg setValue:@YES forKey:@"ignoreShadowsDisplay"];
            SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                                  configuration:cfg delegate:nws];
            NSError *err = nil;
            if (![stream addStreamOutput:nws type:SCStreamOutputTypeScreen
                      sampleHandlerQueue:dispatch_get_global_queue(
                          lsm_trigger(@"fps-cb-qos-low")
                              ? QOS_CLASS_USER_INITIATED
                              : QOS_CLASS_USER_INTERACTIVE, 0)
                          error:&err]) {
                g_window_stream_fail[key] = [NSDate date];
                continue;
            }
            nws.stream = stream; nws.startedAt = [NSDate date];
            nws.lastResizeAt = nws.startedAt;
            g_window_streams[key] = nws;
            started++;
            NSLog(@"[lsm-guest-agent] window stream start wid=%llu size=%.0fx%.0f density=%.2f",
                  nws.wid, rect.size.width, rect.size.height, density);
            [stream startCaptureWithCompletionHandler:^(NSError *e) {
                if (e) {
                    NSLog(@"[lsm-guest-agent] window stream wid=%llu start error=%@",
                          nws.wid, e);
                    nws.failed = YES;
                }
            }];
        }
        // Streams for windows no longer wanted (closed/minimized).
        for (NSNumber *key in [g_window_streams.allKeys copy])
            if (![wanted containsObject:key]) stop_window_stream(key);
    }
}
static BOOL window_stream_live(uint64_t wid) {
    LsmWindowStream *ws = g_window_streams[@(wid)];
    if (!ws || ws.failed || ws.frameCount == 0) return NO;
    NSDate *last = nil;
    @synchronized (ws) { last = ws.lastCallbackAt; }
    return last && [last timeIntervalSinceNow] > -1.2;
}
#endif

// Per-window SCStream probe (user question 2026-12-08: can sharing
// be per-window instead of full-display crop?). Triggered once by
// creating ~/.local/share/lsm/sck-per-window-probe; runs desktop-
// independent window streams for up to 3 on-screen normal windows
// for 6 s alongside the display stream and logs complete/idle
// callback counts. Never uses SCScreenshotManager (private window
// picker dialog). Results decide whether per-window streams can
// replace the display crop without losing 30 fps.
static void maybe_run_per_window_probe(void) {
#if LSM_HAVE_SCK
    static NSDate *lastProbe = nil;
    if (lastProbe && [lastProbe timeIntervalSinceNow] > -60.0) return;
    NSString *trigger = [NSHomeDirectory() stringByAppendingPathComponent:
        @".local/share/lsm/sck-per-window-probe"];
    if (![[NSFileManager defaultManager] fileExistsAtPath:trigger]) return;
    [[NSFileManager defaultManager] removeItemAtPath:trigger error:nil];
    lastProbe = [NSDate date];
    float density = g_capture_density;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (@available(macOS 14.0, *)) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block SCShareableContent *content = nil;
            [SCShareableContent getShareableContentWithCompletionHandler:
                ^(SCShareableContent *c, NSError *e) {
                    content = c; dispatch_semaphore_signal(sem); }];
            if (dispatch_semaphore_wait(sem,
                    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0 ||
                !content) {
                NSLog(@"[lsm-guest-agent] per-window probe: no shareable content");
                return;
            }
            NSMutableArray *streams = [NSMutableArray array];
            for (id win in content.windows) {
                if (streams.count >= 3) break;
                if (![win isOnScreen]) continue;
                if ([win windowLayer] != 0) continue;
                CGRect f = [win frame];
                if (f.size.width < 200 || f.size.height < 150) continue;
                NSString *owner = [[win owningApplication] applicationName] ?: @"?";
                LsmWindowStream *ws = [LsmWindowStream new];
                ws.wid = [win windowID]; ws.density = density;
                ws.size = f.size; ws.sourceRect = CGRectMake(0, 0, f.size.width, f.size.height);
                SCContentFilter *filter = [[SCContentFilter alloc]
                    initWithDesktopIndependentWindow:win];
                SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
                cfg.width = (size_t)MAX(1, lround(f.size.width * density));
                cfg.height = (size_t)MAX(1, lround(f.size.height * density));
                cfg.pixelFormat = kCVPixelFormatType_32BGRA;
                cfg.showsCursor = NO;
                cfg.scalesToFit = YES;
                cfg.minimumFrameInterval = CMTimeMake(1, 60);
                cfg.queueDepth = 3;
                if ([cfg respondsToSelector:@selector(setCapturesAudio:)])
                    [cfg setValue:@NO forKey:@"capturesAudio"];
                if ([cfg respondsToSelector:@selector(setIgnoreShadowsDisplay:)])
                    [cfg setValue:@YES forKey:@"ignoreShadowsDisplay"];
                SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                                      configuration:cfg delegate:ws];
                NSError *err = nil;
                if (![stream addStreamOutput:ws type:SCStreamOutputTypeScreen
                          sampleHandlerQueue:dispatch_get_global_queue(
                              QOS_CLASS_USER_INTERACTIVE, 0) error:&err]) {
                    NSLog(@"[lsm-guest-agent] per-window probe wid=%llu owner=%@ addOutput error=%@",
                          ws.wid, owner, err);
                    continue;
                }
                ws.stream = stream; ws.startedAt = [NSDate date];
                [streams addObject:ws];
                NSLog(@"[lsm-guest-agent] per-window probe start wid=%llu owner=%@ frame=%.0fx%.0f cfg=%zux%zu density=%.2f",
                      ws.wid, owner, f.size.width, f.size.height,
                      cfg.width, cfg.height, density);
                [stream startCaptureWithCompletionHandler:^(NSError *e) {
                    NSLog(@"[lsm-guest-agent] per-window probe wid=%llu start error=%@",
                          ws.wid, e);
                    if (e) ws.failed = YES;
                }];
            }
            if (!streams.count) {
                NSLog(@"[lsm-guest-agent] per-window probe: no suitable windows");
                return;
            }
            [NSThread sleepForTimeInterval:6.0];
            for (LsmWindowStream *ws in streams) {
                NSLog(@"[lsm-guest-agent] per-window probe result wid=%llu complete=%llu idle=%llu frame=%ux%u failed=%d",
                      ws.wid, ws.frameCount, ws.idleCount,
                      ws.frameW, ws.frameH, ws.failed);
                [ws.stream stopCaptureWithCompletionHandler:nil];
            }
        }
    });
#endif
}

// Time-based cadence gate replacing tick-count throttles. The
// tick-count versions assumed a ~16.7 ms tick (menu 1/6 = 100 ms,
// other transient 1/30 = 500 ms, descriptor heartbeat 1/120 =
// 2 s), but the 1 ms pacing wait made ticks ~3-5 ms, so every
// throttle fired 3-4.5x more often than intended and the extra
// enumeration/capture work jittered the frame path. Keyed by
// window id + cadence class; returns YES (and stamps) when due.
static BOOL lsm_cadence_due(uint64_t wid, int cls, double interval) {
    static NSMutableDictionary<NSNumber *, NSNumber *> *last = nil;
    if (!last) last = [NSMutableDictionary dictionary];
    NSNumber *key = @(wid * 8 + (uint64_t)cls);
    double now = CACurrentMediaTime();
    NSNumber *prev = last[key];
    if (prev && now - prev.doubleValue < interval) return NO;
    // Stamp with a wid-derived phase so windows sharing a cadence
    // do not all come due on the same tick.
    last[key] = @(now + (wid % 10) * interval * 0.02);
    return YES;
}

static void sync_visible_windows(int fd) {
    static BOOL logged_hidden = NO;
    if (!g_rootless_visible) {
#if LSM_HAVE_SCK
        // Log/stop only on the transition into Desktop mode. This
        // runs every sync tick; logging unconditionally emitted
        // ~45 lines/s forever (measured 2026-12-22: +1352 lines in
        // 30 s idle, agent+logd ~2% of a vCPU, 9 MB err log in
        // 27 min) and kept waking the guest while it should idle.
        if (g_focus_stream.stream) {
            [g_focus_stream.stream stopCaptureWithCompletionHandler:nil];
            g_focus_stream = nil;
            logged_hidden = NO;
        }
        if (g_window_streams.count) {
            for (NSNumber *key in [g_window_streams.allKeys copy])
                stop_window_stream(key);
            logged_hidden = NO;
        }
        if (!logged_hidden) {
            logged_hidden = YES;
            NSLog(@"[lsm-guest-agent] rootless hidden (Desktop mode); capture stopped");
        }
#endif
        return; // no descriptors, no frames, no screen sharing
    }
    logged_hidden = NO;
    maybe_run_per_window_probe();
    static NSDate *lastSync = nil;
    static double tickMsAccum = 0; static int tickCount = 0;
    NSDate *syncStart = [NSDate date];
    if (!g_stat_since) g_stat_since = syncStart;
    // Exact refresh after scroll-shift: rows accepted as similar
    // carry stale antialiasing; once input stops, clear the diff
    // base so the next capture is a full exact frame.
    {
        double nowMedia = CACurrentMediaTime();
        if (g_last_shift_at > g_last_exact_at &&
            nowMedia - g_last_input_at > 0.35 &&
            nowMedia - g_last_shift_at > 0.35) {
            [g_prev_frames removeAllObjects];
            [g_prev_dims removeAllObjects];
            g_last_exact_at = nowMedia;
        }
    }
    if (lastSync) {
        tickMsAccum += [syncStart timeIntervalSinceDate:lastSync] * 1000;
        tickCount++;
    }
    lastSync = syncStart;
    if ([syncStart timeIntervalSinceDate:g_stat_since] >= 5.0) {
        double secs = [syncStart timeIntervalSinceDate:g_stat_since];
#if LSM_HAVE_SCK
        NSMutableString *winStats = [NSMutableString string];
        for (NSNumber *k in g_window_streams) {
            LsmWindowStream *ws = g_window_streams[k];
            NSDate *lastCb = nil;
            @synchronized (ws) { lastCb = ws.lastCallbackAt; }
            [winStats appendFormat:@" wid%llu:c%llu/x%llu/cb%.1f",
                k.unsignedLongLongValue, ws.frameCount,
                ws.coalescedCount,
                lastCb ? -[lastCb timeIntervalSinceNow] : -1.0];
        }
        NSLog(@"[lsm-guest-agent] winstats identical=%llu%@", g_stat_identical, winStats);
        g_stat_identical = 0;
#endif
        NSLog(@"[lsm-guest-agent] stats tick=%.1fms capture=%.1fmsx%llu "
              "proc=%.1fms send=%.1fms "
              "frames=%.1f/s bytes=%.2fMB/s shifts=%llu stream_complete=%llu idle=%llu win_complete=%llu ticks=%d input_age=%.2f "
              "bands=lz4%llu/rle%llu/zlib%llu/raw%llu dirty=%.2f",
              tickCount ? tickMsAccum / tickCount : 0,
              g_stat_captures ? g_stat_capture_ms / g_stat_captures : 0,
              g_stat_captures,
              g_stat_frames_sent ? g_stat_proc_ms / g_stat_frames_sent : 0,
              g_stat_frames_sent ? g_stat_send_ms / g_stat_frames_sent : 0,
              g_stat_frames_sent / secs,
              g_stat_bytes_sent / secs / 1048576.0,
              g_stat_shifts,
#if LSM_HAVE_SCK
              g_focus_stream ? g_focus_stream.frameCount : 0,
              g_focus_stream ? g_focus_stream.idleCount : 0,
              (uint64_t)[[g_window_streams.allValues valueForKeyPath:@"@sum.frameCount"] unsignedLongLongValue],
              tickCount,
              CACurrentMediaTime() - g_last_input_at,
              g_stat_band_lz4, g_stat_band_rle, g_stat_band_zlib, g_stat_band_raw,
              g_stat_frame_rows ?
                  (double)g_stat_dirty_rows / g_stat_frame_rows : 0);
#else
              0ULL, 0ULL, 0ULL, tickCount,
              CACurrentMediaTime() - g_last_input_at,
              g_stat_band_lz4, g_stat_band_rle, g_stat_band_zlib, g_stat_band_raw,
              g_stat_frame_rows ?
                  (double)g_stat_dirty_rows / g_stat_frame_rows : 0);
#endif
        g_stat_since = syncStart; tickMsAccum = 0; tickCount = 0;
        g_stat_frames_sent = 0; g_stat_bytes_sent = 0;
        g_stat_capture_ms = 0; g_stat_captures = 0;
        g_stat_proc_ms = 0; g_stat_send_ms = 0; g_stat_shifts = 0;
        g_stat_band_lz4 = 0; g_stat_band_rle = 0; g_stat_band_zlib = 0; g_stat_band_raw = 0;
        g_stat_dirty_rows = 0; g_stat_frame_rows = 0;
    }
    // Window enumeration (CGWindowList + descriptor diffing) costs
    // several ms and runs on the frame thread; at 50 ms reuse it
    // still landed inside ~1 frame in 3 and jittered presented
    // intervals. Reuse for 400 ms instead (0.3.23: enumeration
    // on the frame thread still coalesced ~1 frame per pass at
    // 200 ms). Focus/new-window detection lag is bounded by
    // input: a click/key since the last enumeration
    // re-enumerates after 50 ms, so the focused stream
    // promotion after a click is not delayed by the full
    // 400 ms. Frames keep flowing from the streams meanwhile.
    static NSMutableArray<NSDictionary *> *cachedQueue = nil;
    static NSMutableArray<NSDictionary *> *cachedOverlays = nil;
    static NSMutableSet<NSNumber *> *cachedCurrent = nil;
    static NSDate *lastEnumAt = nil;
    static double lastEnumMedia = 0;
    static uint64_t cachedFocusedWid = 0;
    static CGRect cachedFocusedRect;
    double enumAge = lastEnumAt
        ? [syncStart timeIntervalSinceDate:lastEnumAt] : 1e9;
    BOOL freshEnum = !cachedQueue || !lastEnumAt ||
        enumAge >= (lsm_trigger(@"fps-enum1s") ? 1.0 : 0.4) ||
        (enumAge >= 0.05 && g_last_input_at > lastEnumMedia);
    if (!g_known_windows) g_known_windows = [NSMutableSet set];
    NSMutableSet<NSNumber *> *current = [NSMutableSet set];
    // CGWindowList is front-to-back; its first normal window is the
    // focused one. (NSWorkspace frontmostApplication is stale in this
    // agent: it has no NSApplication run loop to track activations.)
    BOOL focusAssigned = NO;
    // Capture queue: descriptors go out first, then windows are captured
    // in parallel (serial SCK capture of 3 windows ran at ~2 fps).
    NSMutableArray<NSDictionary *> *captureQueue = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *overlayRects = [NSMutableArray array];
    // Descriptor heartbeat every 2 s (time-based; the old
    // tick % 120 assumed 16.7 ms ticks and fired ~0.5 s).
    static double lastDescHeartbeat = 0;
    BOOL descHeartbeat = freshEnum &&
        CACurrentMediaTime() - lastDescHeartbeat >= 2.0;
    if (descHeartbeat) lastDescHeartbeat = CACurrentMediaTime();
    uint64_t focusedWid = 0;
    CGRect focusedRect = CGRectZero;
    CFArrayRef list = NULL;
    if (freshEnum) {
    list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID
    );
    if (!list) return;
    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
        NSNumber *layer = info[(id)kCGWindowLayer];
        int layerValue = layer ? layer.intValue : 0;
        {
            NSString *o = info[(id)kCGWindowOwnerName] ?: @"";
            if ([o isEqualToString:@"universalAccessAuthWarn"] ||
                [o containsString:@"Notification"] ||
                [o containsString:@"通知"]) {
                NSDictionary *bd = info[(id)kCGWindowBounds];
                CGRect br = CGRectZero;
                if (bd) CGRectMakeWithDictionaryRepresentation(
                    (__bridge CFDictionaryRef)bd, &br);
                // Notification Center owns a full-display layer-21
                // container even with no banner; only banner-sized
                // overlays count, or every window would be treated
                // as overlapped forever.
                if (br.size.width >= 16 && br.size.height >= 16 &&
                    br.size.width < 1000 && br.size.height < 400) {
                    // Record z-order: CGWindowList is front-to-back,
                    // so an overlay only lies over windows listed
                    // after it. Desktop widgets (Notification Center,
                    // behind every app window) intersected the focused
                    // window's rect and forced nominal-density polling
                    // capture at ~7 fps whenever a window sat over the
                    // widget area (measured tick=26ms capture=52ms).
                    [overlayRects addObject:@{
                        @"rect": [NSValue valueWithRect:NSRectFromCGRect(br)],
                        @"z": @(i)}];
                    static NSDate *lastOverlayLog = nil;
                    if (!lastOverlayLog ||
                        [lastOverlayLog timeIntervalSinceNow] < -30.0) {
                        lastOverlayLog = [NSDate date];
                        NSLog(@"[lsm-guest-agent] overlay owner=%@ layer=%d z=%ld rect=%@",
                              o, layerValue, (long)i,
                              NSStringFromRect(NSRectFromCGRect(br)));
                    }
                }
            }
        }
        // Normal windows plus the transient surfaces apps open from
        // Finder and elsewhere: floating panels (3), modal dialogs (8),
        // status/popover windows (25) and context menus (101). Each
        // becomes its own rootless host window so right-click menus,
        // sheets and popovers are visible and clickable. Desktop
        // elements, the Dock, menu bar and notification layers stay out.
        if (!(layerValue == 0 || layerValue == 3 || layerValue == 8 ||
              layerValue == 25 || layerValue == 101)) {
            NSDictionary *bd = info[(id)kCGWindowBounds];
            CGRect br = CGRectZero;
            if (bd) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bd, &br);
            static NSDate *lastDropLog = nil;
            if (br.size.width >= 200 && br.size.height >= 100 &&
                (!lastDropLog || [lastDropLog timeIntervalSinceNow] < -10.0)) {
                lastDropLog = [NSDate date];
                NSLog(@"[lsm-guest-agent] window dropped by layer filter owner=%@ layer=%d rect=%@",
                      info[(id)kCGWindowOwnerName] ?: @"", layerValue,
                      NSStringFromRect(NSRectFromCGRect(br)));
            }
            continue;
        }

        NSString *owner = info[(id)kCGWindowOwnerName] ?: @"";
        NSString *winName = info[(id)kCGWindowName] ?: @"";
        // Notification banners / Notification Center fragments must
        // never become rootless windows (owner name is localized,
        // e.g. 通知センター, and the banner process varies). App
        // dialogs and context menus do not match these owners.
        if ([owner isEqualToString:@"Window Server"] ||
            [owner isEqualToString:@"Dock"] ||
            [owner isEqualToString:@"Control Center"] ||
            [owner containsString:@"Notification"] ||
            [owner containsString:@"通知"] ||
            [owner isEqualToString:@"universalAccessAuthWarn"] ||
            [owner isEqualToString:@"lsm-guest-agent"] ||
            [winName containsString:@"バックグラウンドでのアクティビティ"] ||
            [winName containsString:@"Background Activity"]) continue;

        uint64_t wid = [info[(id)kCGWindowNumber] unsignedLongLongValue];
        uint32_t pid = [info[(id)kCGWindowOwnerPID] unsignedIntValue];
        NSString *name = info[(id)kCGWindowName] ?: owner;
        NSDictionary *boundsDict = info[(id)kCGWindowBounds];
        CGRect rect = CGRectZero;
        if (boundsDict) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &rect);
        if (rect.size.width < 16 || rect.size.height < 16) continue;
        if (pid == 0) continue; // system pills/fragments, not app windows
        // Menu-bar / status-item fragments (search, input menu, clock,
        // Wi-Fi, ...) are not app windows: never show them rootless.
        // Right-click menus (101), dialogs, sheets and popovers below
        // the menu bar still pass.
        if (layerValue == 25 && rect.origin.y < 48 && rect.size.height <= 40) continue;
        if ([winName isEqualToString:@"AudioVideoModule"]) continue;
        if (layerValue == 24) continue; // menu bar itself
        // Title-bar-height fragments (screen-sharing/status pills that
        // some apps own at layer 0) are not usable app windows.
        if (layerValue == 0 && rect.size.height < 40) continue;

        if (!g_window_bounds) g_window_bounds = [NSMutableDictionary dictionary];
        if (!g_window_pids) g_window_pids = [NSMutableDictionary dictionary];
        g_window_bounds[@(wid)] = [NSValue valueWithRect:NSRectFromCGRect(rect)];
        g_window_pids[@(wid)] = @(pid);
        if (!g_window_layers) g_window_layers = [NSMutableDictionary dictionary];
        g_window_layers[@(wid)] = @(layerValue);
        if (layerValue == 0 && rect.size.width >= 200 && rect.size.height >= 100) {
            // Only a stable rect is the normal bounds: minimize/
            // restore animation frames shrink/grow every tick and
            // must not overwrite the pre-minimize geometry.
            if (!g_last_rect) g_last_rect = [NSMutableDictionary dictionary];
            NSRect last = g_last_rect[@(wid)].rectValue;
            if (fabs(last.origin.x - rect.origin.x) <= 2 &&
                fabs(last.origin.y - rect.origin.y) <= 2 &&
                fabs(last.size.width - rect.size.width) <= 2 &&
                fabs(last.size.height - rect.size.height) <= 2) {
                if (!g_normal_bounds) g_normal_bounds = [NSMutableDictionary dictionary];
                g_normal_bounds[@(wid)] = [NSValue valueWithRect:NSRectFromCGRect(rect)];
            }
            g_last_rect[@(wid)] = [NSValue valueWithRect:NSRectFromCGRect(rect)];
        }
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
        if ([bundleId containsString:@"notificationcenter"] ||
            [bundleId containsString:@"usernotificationcenter"]) continue;
        NSString *titleWithBundle = bundleId.length
            ? [NSString stringWithFormat:@"%@\n%@", name, bundleId] : name;
        if (!g_window_titles) g_window_titles = [NSMutableDictionary dictionary];
        g_window_titles[@(wid)] = titleWithBundle;
        if (g_minimized_windows && [g_minimized_windows containsObject:@(wid)]) {
            [g_minimized_windows removeObject:@(wid)];
            [g_desc_cache removeObjectForKey:@(wid)]; // re-announce visible
            NSLog(@"[lsm-guest-agent] window unminimized wid=%llu", wid);
        }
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

        // Descriptors only when something changed (or every ~2 s as a
        // heartbeat): re-sending every window every tick churned the
        // host compositor and the link for no visible gain.
        if (!g_desc_cache) g_desc_cache = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSNumber *, NSString *> *descCache = g_desc_cache;
        char sigBuf[640];
        snprintf(sigBuf, sizeof(sigBuf), "%d,%d,%d,%d,%d,%u,%.2f,%s",
            desc.x, desc.y, desc.width, desc.height, desc.focused,
            desc.style_flags, desc.scale_factor, titleUtf8);
        NSString *sig = [NSString stringWithUTF8String:sigBuf];
        BOOL isNewWindow = ![g_known_windows containsObject:@(wid)];
        if (isNewWindow) {
            // Window-id reuse: a stale prev frame would make the
            // first frame a dirty span the host cannot apply to its
            // empty retained frame.
            [g_prev_frames removeObjectForKey:@(wid)];
            [g_prev_dims removeObjectForKey:@(wid)];
        }
        if (isNewWindow)
            NSLog(@"[lsm-guest-agent] window appeared wid=%llu owner=%@ title=%@ layer=%d rect=%@",
                  wid, owner, name, layerValue, NSStringFromRect(NSRectFromCGRect(rect)));
        if (isNewWindow || ![descCache[@(wid)] isEqualToString:sig] || descHeartbeat) {
            descCache[@(wid)] = sig;
            NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(desc) + titleLen];
            [buf appendBytes:&desc length:sizeof(desc)];
            if (titleLen > 0) [buf appendBytes:titleUtf8 length:titleLen];
            send_frame(fd, 2 /* Window */, 0x0102 /* WindowUpdated */, buf.bytes, (uint32_t)buf.length);
        }

        // Focused window and transient surfaces capture every tick;
        // unfocused windows every 3rd tick so animation in the window
        // being used is not starved by background windows.
        if (desc.focused) { focusedWid = wid; focusedRect = rect; }
        BOOL urgent = desc.focused || layerValue != 0 || isNewWindow;
        [captureQueue addObject:@{
            @"wid": @(wid),
            @"pid": @(pid),
            @"rect": [NSValue valueWithRect:NSRectFromCGRect(rect)],
            @"urgent": @(urgent),
            @"new": @(isNewWindow),
            @"layer": @(layerValue),
            @"z": @(i),
        }];
    }

    cachedQueue = [captureQueue copy];
    cachedOverlays = [overlayRects copy];
    cachedCurrent = [current copy];
    cachedFocusedWid = focusedWid;
    if (focusedWid) g_frontmost_wid = focusedWid;
    cachedFocusedRect = focusedRect;
    lastEnumAt = syncStart;
    lastEnumMedia = CACurrentMediaTime();
    } else {
        captureQueue = [cachedQueue mutableCopy];
        overlayRects = [cachedOverlays mutableCopy] ?: [NSMutableArray array];
        current = [cachedCurrent mutableCopy];
        focusedWid = cachedFocusedWid;
        focusedRect = cachedFocusedRect;
    }
#if LSM_HAVE_SCK
    CGRect unionRect = focusedRect;
    for (NSDictionary *job in captureQueue) {
        CGRect r = [job[@"rect"] rectValue];
        unionRect = CGRectIsEmpty(unionRect) ? r : CGRectUnion(unionRect, r);
    }
    BOOL displayPrimary = lsm_trigger(@"fps-display-primary");
    if (displayPrimary) {
        // Diagnostic: display stream as the primary path. Stop
        // per-window streams so WindowServer is not compositing
        // both; the crop path below sends every window.
        for (NSNumber *key in [g_window_streams.allKeys copy])
            stop_window_stream(key);
    } else {
        ensure_window_streams(captureQueue, g_capture_density, focusedWid);
    }
    // Full-display sharing is only a fallback now: start it when
    // the focused window has no live per-window stream (failed, or
    // no frame within the grace period after creation).
    BOOL focusedPerWindow = !displayPrimary && focusedWid &&
        window_stream_live(focusedWid);
    LsmWindowStream *focusedStream = focusedWid ? g_window_streams[@(focusedWid)] : nil;
    NSDate *focusedFirstTry = focusedWid
        ? g_window_stream_first_try[@(focusedWid)] : nil;
    BOOL focusedGrace = !displayPrimary &&
        ((focusedStream && !focusedStream.failed &&
        [focusedStream.startedAt timeIntervalSinceNow] > -3.0) ||
        (focusedFirstTry &&
         [focusedFirstTry timeIntervalSinceNow] > -3.0 &&
         !g_window_stream_fail[@(focusedWid)]));
    if (!focusedPerWindow && !focusedGrace && focusedWid)
        ensure_focus_stream(focusedWid, unionRect, g_capture_density);
    else if (focusedPerWindow && g_focus_stream.stream) {
        [g_focus_stream.stream stopCaptureWithCompletionHandler:nil];
        g_focus_stream = nil;
        NSLog(@"[lsm-guest-agent] per-window sharing active; display stream stopped");
    }
    // Send dirty per-window frames (whole window, no crop).
    NSMutableSet<NSNumber *> *perWindowSent = [NSMutableSet set];
    // Adaptive idle throttle (see stream_process_throttled):
    // identical-frame streaks are coalesced to 25 ms, but
    // input-free animation whose frames keep changing is
    // processed at stream rate. The decision is taken ONCE per
    // tick and shared with the display-stream section below:
    // when each section evaluated it separately, the per-window
    // section consumed the process slot (updating
    // g_last_stream_process_at) and the display section then
    // always saw itself throttled, so once the per-window
    // streams died and an identical streak built up, the
    // display fallback froze rootless permanently (measured
    // 2026-12-08: display complete 58/s, frames sent 0).
    BOOL idleThrottled = stream_process_throttled();
    if (!idleThrottled)
        g_last_stream_process_at = CACurrentMediaTime();
    {
        if (!idleThrottled) {
            for (NSDictionary *job in captureQueue) {
                if ([job[@"layer"] intValue] != 0) continue;
                NSNumber *key = job[@"wid"];
                LsmWindowStream *ws = g_window_streams[key];
                if (!ws || ws.failed) continue;
                // Unfocused: process at most every 100 ms (matches
                // the unfocused stream rate). The tick stagger alone
                // still diffed a static window ~18x/s.
                if (![job[@"urgent"] boolValue] &&
                    CACurrentMediaTime() - ws.lastProcessAt <
                        (ws.identicalStreak >= 3 ? 0.5 : 0.1))
                    continue;
                // Wid-derived phase: unfocused windows do not all
                // come due on the same tick and stretch it.
                ws.lastProcessAt = CACurrentMediaTime() +
                    ([job[@"wid"] unsignedLongLongValue] % 10) * 0.002;
                CVPixelBufferRef pb = NULL;
                uint32_t fw = 0, fh = 0;
                uint64_t capturedUs = 0;
                CGRect dirtyUnion = CGRectNull;
                BOOL dirtyUnionValid = NO;
                @synchronized (ws) {
                    if (ws.dirty && ws.latestBuffer) {
                        dirtyUnion = ws.dirtyUnion;
                        dirtyUnionValid = ws.dirtyUnionValid;
                        ws.dirtyUnionValid = NO;
                        // Take ownership instead of retaining: the
                        // stream pool (queueDepth 3) is not held
                        // hostage while we encode under lock.
                        pb = ws.latestBuffer;
                        ws.latestBuffer = NULL;
                        fw = ws.frameW; fh = ws.frameH;
                        ws.dirty = NO;
                        if (ws.lastCompleteAt)
                            capturedUs = (uint64_t)(
                                ws.lastCompleteAt.timeIntervalSince1970 *
                                1000000.0);
                    }
                }
                if (!pb) continue;
                // Dirty-rect row range. Rect coordinates: SCK
                // reports them in content points; at density > 1
                // a union that fits the point size is scaled up
                // (over-covering is safe, under-covering leaves
                // stale rows). A union exceeding the point size
                // but fitting the frame is already in pixels.
                // Anything else (or a union starting above the
                // window) falls back to the full diff.
                uint32_t dirtyY0 = 0, dirtyY1 = 0;
                if (dirtyUnionValid && !CGRectIsNull(dirtyUnion) &&
                    dirtyUnion.origin.y >= -1.0) {
                    double scale = 1.0;
                    if (ws.density > 1.05f &&
                        CGRectGetMaxX(dirtyUnion) <= ws.size.width + 2.0 &&
                        CGRectGetMaxY(dirtyUnion) <= ws.size.height + 2.0)
                        scale = ws.density;
                    double y0 = dirtyUnion.origin.y * scale - 8.0;
                    double y1 = CGRectGetMaxY(dirtyUnion) * scale + 8.0;
                    if (y1 > 0 && y0 < fh) {
                        dirtyY0 = y0 <= 0 ? 0 : (uint32_t)y0;
                        dirtyY1 = y1 >= fh ? fh : (uint32_t)ceil(y1);
                        if (dirtyY1 <= dirtyY0) { dirtyY0 = 0; dirtyY1 = 0; }
                    }
                }
                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                uint64_t sentBefore = g_frames_sent_total;
                send_window_frame_strided_ts(
                    fd, key.unsignedLongLongValue, fw, fh,
                    CVPixelBufferGetBaseAddress(pb),
                    CVPixelBufferGetBytesPerRow(pb), capturedUs,
                    dirtyY0, dirtyY1);
                if (g_frames_sent_total > sentBefore)
                    ws.identicalStreak = 0;
                else
                    ws.identicalStreak++;
                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                CVPixelBufferRelease(pb);
                [perWindowSent addObject:key];
            }
        }
    }
    // A stream is usable only while it keeps calling back. The old
    // check (frameCount > 0 once) froze rootless windows on the last
    // streamed frame when the stream went silent after login.
    BOOL streamLive = NO;
    if (g_focus_stream && g_focus_stream.frameCount > 0) {
        NSDate *last = nil;
        NSDate *lastComplete = nil;
        @synchronized (g_focus_stream) {
            last = g_focus_stream.lastCallbackAt;
            lastComplete = g_focus_stream.lastCompleteAt;
        }
        streamLive = last && [last timeIntervalSinceNow] > -1.2;
        // Idle callbacks can keep arriving while complete frames
        // stop for good (measured: idle count climbing, complete
        // frozen, scroll produced no frames and the old restart
        // check never fired because polling frames were identical
        // and dropped). If the user is actively inputting but no
        // complete frame has arrived for over a second, treat the
        // stream as dead: polling supplements this tick and the
        // stream restarts (at most every 4 s).
        static NSDate *lastDeadRestart = nil;
        BOOL recentInput = CACurrentMediaTime() - g_last_input_at < 2.0;
        if (streamLive && recentInput && lastComplete &&
            [lastComplete timeIntervalSinceNow] < -1.0 &&
            [g_focus_stream.startedAt timeIntervalSinceNow] < -2.0) {
            streamLive = NO;
            // Restarting the stream re-asks the private-window-
            // picker bypass prompt until it is granted for this
            // binary; restarting every 4 s stacked dozens of
            // dialogs over the desktop and blocked input. Restart
            // at most once a minute, and never while a system
            // overlay dialog is already on screen.
            if (overlayRects.count == 0 &&
                (!lastDeadRestart ||
                 [lastDeadRestart timeIntervalSinceNow] < -60.0)) {
                NSLog(@"[lsm-guest-agent] display stream complete frames "
                      "stopped %.1fs ago during input; restarting",
                      -[lastComplete timeIntervalSinceNow]);
                [g_focus_stream.stream
                    stopCaptureWithCompletionHandler:nil];
                g_focus_stream.failed = YES;
                g_stream_last_fail =
                    [NSDate dateWithTimeIntervalSinceNow:-1.5];
                lastDeadRestart = [NSDate date];
            }
        }
        // Silence is normal when nothing on screen changes (idle
        // callbacks stop on this guest), and polling below supplements
        // while silent. But this guest's stream also dies permanently
        // after ~25 complete frames: if content is demonstrably
        // changing (polling frames are being sent) yet the stream has
        // been silent for seconds, restart it (at most every 4 s).
        static NSDate *lastStreamRestart = nil;
        static uint64_t sentAtLastCheck = 0;
        static NSDate *sentCheckAt = nil;
        if (!streamLive && last && [last timeIntervalSinceNow] < -4.0 &&
            overlayRects.count == 0 &&
            (!lastStreamRestart ||
             [lastStreamRestart timeIntervalSinceNow] < -60.0)) {
            uint64_t sentNow = g_frames_sent_total;
            BOOL changing = sentCheckAt &&
                [sentCheckAt timeIntervalSinceNow] < -3.0 &&
                [sentCheckAt timeIntervalSinceNow] > -8.0 &&
                sentNow - sentAtLastCheck >= 30;
            // Only re-baseline every few seconds; updating every tick
            // would keep the delta at ~0 and never detect change.
            if (!sentCheckAt ||
                [sentCheckAt timeIntervalSinceNow] < -3.0) {
                sentAtLastCheck = sentNow;
                sentCheckAt = [NSDate date];
            }
            if (changing) {
                NSLog(@"[lsm-guest-agent] display stream silent %.1fs "
                      "while content changes; restarting",
                      -[last timeIntervalSinceNow]);
                [g_focus_stream.stream
                    stopCaptureWithCompletionHandler:nil];
                g_focus_stream.failed = YES;
                // Short backoff: ensure_focus_stream recreates after
                // ~0.5 s instead of the full 2 s failure backoff.
                g_stream_last_fail =
                    [NSDate dateWithTimeIntervalSinceNow:-1.5];
                lastStreamRestart = [NSDate date];
            }
        }
    }
    if (streamLive) {
        // Idle throttle: shared per-tick decision from the
        // per-window section above (see there for the freeze
        // this sharing fixes). The dirty flag stays set while
        // throttled so the latest frame is still sent, just
        // coalesced to 25 ms.
        CVPixelBufferRef pb = NULL; uint32_t fw = 0, fh2 = 0;
        float streamDensity = g_focus_stream.density;
        CGRect streamSrc = g_focus_stream.sourceRect;
        uint64_t streamCapturedUs = 0;
        @synchronized (g_focus_stream) {
            if (!idleThrottled && g_focus_stream.dirty &&
                g_focus_stream.latestBuffer) {
                pb = CVPixelBufferRetain(g_focus_stream.latestBuffer);
                fw = g_focus_stream.frameW; fh2 = g_focus_stream.frameH;
                g_focus_stream.dirty = NO;
                if (g_focus_stream.lastCompleteAt)
                    streamCapturedUs = (uint64_t)(
                        g_focus_stream.lastCompleteAt.timeIntervalSince1970 *
                        1000000.0);
            }
        }
        NSMutableArray *transientJobs = [NSMutableArray array];
        for (NSDictionary *job in captureQueue)
            if ([job[@"layer"] intValue] == 0 &&
                !window_stream_live([job[@"wid"] unsignedLongLongValue]) &&
                ([job[@"urgent"] boolValue] ||
                 lsm_cadence_due([job[@"wid"] unsignedLongLongValue], 4, 0.1)))
                [transientJobs addObject:job];
            else if ([job[@"layer"] intValue] != 0 &&
                ([job[@"new"] boolValue] ||
                 lsm_cadence_due([job[@"wid"] unsignedLongLongValue], 2,
                     [job[@"layer"] intValue] >= 100 ? 0.1 : 0.5)))
                [transientJobs addObject:job];
        if (pb) {
            // Crop every window from the streamed region. Crop math
            // uses the density/sourceRect the stream was configured
            // with, not the current request, so a scale change or
            // stream restart cannot shear frames.
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *src = CVPixelBufferGetBaseAddress(pb);
            size_t srcStride = CVPixelBufferGetBytesPerRow(pb);
            for (NSDictionary *job in captureQueue) {
                // Transient surfaces (dialogs/menus/popovers) are
                // captured per-window below, not cropped from the
                // display stream: the stream has no alpha, so their
                // transparent margins showed the black/desktop behind
                // them as a huge reflected background.
                if ([job[@"layer"] intValue] != 0) continue;
                if ([perWindowSent containsObject:job[@"wid"]] ||
                    window_stream_live([job[@"wid"] unsignedLongLongValue]))
                    continue; // shared per-window, not cropped
                // A system overlay (private-window-picker dialog,
                // notification) lying over this window would be baked
                // into every cropped window beneath it, duplicating
                // the dialog across rootless windows. Capture those
                // windows per-window instead (alpha, no overlay).
                {
                    CGRect jr = [job[@"rect"] rectValue];
                    BOOL overlapped = NO;
                    long jobZ = [job[@"z"] longValue];
                    for (NSDictionary *ov in overlayRects)
                        if ([ov[@"z"] longValue] < jobZ &&
                            CGRectIntersectsRect(jr, [ov[@"rect"] rectValue])) {
                            overlapped = YES; break;
                        }
                    // Same-app child surface (sheet/popover/menu)
                    // in front of this window: it is shared as its
                    // own rootless window, so cropping the parent
                    // from the display stream would bake a second
                    // copy into the parent (Xcode template sheet,
                    // 2026-12-08). Capture the parent per-window
                    // instead; CGWindowListCreateImage with
                    // IncludingWindow returns only this window.
                    if (!overlapped)
                        for (NSDictionary *other in captureQueue)
                            if ([other[@"z"] longValue] < jobZ &&
                                [other[@"pid"] unsignedIntValue] ==
                                    [job[@"pid"] unsignedIntValue] &&
                                CGRectIntersectsRect(
                                    jr, [other[@"rect"] rectValue])) {
                                overlapped = YES; break;
                            }
                    if (overlapped) {
                        // Unfocused overlapped windows capture at
                        // the unfocused rate; per-window capture of
                        // every overlapped window every tick filled
                        // the pipeline and capped scroll at ~8 fps.
                        if (![job[@"urgent"] boolValue] &&
                            !lsm_cadence_due(
                                [job[@"wid"] unsignedLongLongValue], 3, 0.5))
                            continue;
                        NSMutableDictionary *forced = [job mutableCopy];
                        forced[@"layer"] = @1; // per-window capture, do not drop as stale stream frame
                        [transientJobs addObject:forced];
                        continue;
                    }
                }
                // Unfocused windows at 10 Hz: cropping/diffing
                // every window every tick starves the focused one.
                if (![job[@"urgent"] boolValue] &&
                    !lsm_cadence_due(
                        [job[@"wid"] unsignedLongLongValue], 1, 0.1))
                    continue;
                CGRect r = [job[@"rect"] rectValue];
                float d = streamDensity;
                int32_t x = (int32_t)lround((r.origin.x - streamSrc.origin.x) * d);
                int32_t y = (int32_t)lround((r.origin.y - streamSrc.origin.y) * d);
                uint32_t w = (uint32_t)lround(r.size.width * d);
                uint32_t h = (uint32_t)lround(r.size.height * d);
                if (x < 0) { w = (uint32_t)MAX(0, (int32_t)w + x); x = 0; }
                if (y < 0) { h = (uint32_t)MAX(0, (int32_t)h + y); y = 0; }
                if (x >= (int32_t)fw || y >= (int32_t)fh2) continue;
                if (x + (int32_t)w > (int32_t)fw) w = fw - (uint32_t)x;
                if (y + (int32_t)h > (int32_t)fh2) h = fh2 - (uint32_t)y;
                if (w == 0 || h == 0) continue;
                // No crop copy: band workers read strided display
                // rows directly and pack only the changed spans.
                send_window_frame_strided_ts(
                    fd, [job[@"wid"] unsignedLongLongValue], w, h,
                    src + (size_t)y * srcStride + (size_t)x * 4, srcStride,
                    streamCapturedUs, 0, 0);
            }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            CVPixelBufferRelease(pb);
        }
        captureQueue = transientJobs; // normal windows streamed
    } else {
        if (g_focus_stream && g_focus_stream.frameCount == 0 &&
            [g_focus_stream.startedAt timeIntervalSinceNow] < -3.0) {
            NSLog(@"[lsm-guest-agent] display stream no frames in 3s; polling fallback");
            [g_focus_stream.stream stopCaptureWithCompletionHandler:nil];
            g_focus_stream.failed = YES; // ensure_* backs off 10 s
            g_stream_last_fail = [NSDate date];
        }
        // Polling fallback: urgent windows every tick, others 1/10.
        // Windows with a live per-window stream are excluded: they
        // were already sent above and polling them only saturates
        // WindowServer.
        NSMutableArray *rest = [NSMutableArray array];
        for (NSDictionary *job in captureQueue) {
            if ([job[@"layer"] intValue] == 0 &&
                window_stream_live([job[@"wid"] unsignedLongLongValue]))
                continue;
            // Transient surfaces are "urgent" by construction;
            // polling every one every tick (the old fallback
            // behaviour) saturated WindowServer whenever the
            // focused window was per-window and the display
            // stream was stopped. Same cadence as the streamLive
            // branch: new immediately, menus 1/6, others 1/30.
            if ([job[@"layer"] intValue] != 0) {
                if ([job[@"new"] boolValue] ||
                    lsm_cadence_due([job[@"wid"] unsignedLongLongValue], 2,
                        [job[@"layer"] intValue] >= 100 ? 0.1 : 0.5))
                    [rest addObject:job];
            } else if ([job[@"urgent"] boolValue] ||
                       lsm_cadence_due(
                           [job[@"wid"] unsignedLongLongValue], 1, 0.1))
                [rest addObject:job];
        }
        captureQueue = rest;
    }
#endif
    // Capture pipeline: six captures in flight. Screenshot latency
    // in this guest is tens of ms; overlapping captures keeps the
    // presented rate latency-bound instead of tick-bound. Frames go
    // through send_window_frame (identical dropped, partial row-span).
    {
        static NSMutableArray *pending = nil; // @{group, frames}
        if (!pending) pending = [NSMutableArray array];
        // Drain only finished captures. Blocking here on a 52 ms
        // polling capture stalled the whole sync loop (tick=26 ms,
        // stream frames queued behind it); a capture that is not
        // done yet simply lands next tick.
        while (pending.count > 0 &&
               dispatch_group_wait(pending[0][@"group"],
                                   DISPATCH_TIME_NOW) == 0) {
            NSDictionary *slot = pending[0];
            for (id frame in slot[@"frames"]) {
                if (frame == [NSNull null]) continue;
                NSDictionary *f = frame;
#if LSM_HAVE_SCK
                // A polling capture of a normal window that finished
                // after the display stream took over is stale by
                // construction; sending it reverted streamed rows.
                if ([f[@"layer"] intValue] == 0 &&
                    (streamLive ||
                     window_stream_live([f[@"wid"] unsignedLongLongValue])))
                    continue;
#endif
                send_window_frame_ts(fd, [f[@"wid"] unsignedLongLongValue],
                                  [f[@"w"] unsignedIntValue],
                                  [f[@"h"] unsignedIntValue],
                                  ((NSData *)f[@"pixels"]).bytes,
                                  [f[@"capturedUs"] unsignedLongLongValue]);
            }
            [pending removeObjectAtIndex:0];
        }
        // At most two captures in flight: six concurrent per-window
        // captures saturated WindowServer (latency 150 ms -> 1.6 s)
        // and starved the display stream. When both slots are busy
        // this tick's polling capture is skipped, not queued.
        if (captureQueue.count > 0 && pending.count < 2) {
            NSUInteger qn = captureQueue.count;
            NSMutableArray *frames = [NSMutableArray arrayWithCapacity:qn];
            for (NSUInteger i = 0; i < qn; i++) [frames addObject:[NSNull null]];
            NSArray *jobs = [captureQueue copy];
            dispatch_group_t group = dispatch_group_create();
            dispatch_group_async(group,
                dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                dispatch_apply(qn, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                               ^(size_t idx) {
                    @autoreleasepool {
                    NSDate *capStart = [NSDate date];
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
                    // No SCScreenshotManager here: even with Screen
                    // Recording granted it re-asked for private
                    // window-picker bypass on this guest, and the
                    // dialog then appeared inside every rootless
                    // window. HiDPI comes from the display stream;
                    // per-window polling is the nominal fallback.
                    if (create_image) img = create_image(
                        CGRectNull, kCGWindowListOptionIncludingWindow, (CGWindowID)wid,
                        kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution);
                    if (!img) return;
                    uint32_t w = (uint32_t)CGImageGetWidth(img);
                    uint32_t h = (uint32_t)CGImageGetHeight(img);
                    uint32_t stride = w * 4;
                    if (w > 0 && h > 0 && (size_t)stride * h <= 64 * 1024 * 1024) {
                        NSMutableData *pixels = [NSMutableData dataWithLength:(size_t)stride * h];
                        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                        CGContextRef ctx = CGBitmapContextCreate(
                            pixels.mutableBytes, w, h, 8, stride, cs,
                            kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
                        if (ctx) {
                            CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
                            CGContextRelease(ctx);
                            @synchronized (frames) {
                                frames[idx] = @{@"wid": @(wid), @"w": @(w),
                                                @"h": @(h), @"pixels": pixels,
                                                @"layer": job[@"layer"],
                                                @"capturedUs": @((uint64_t)(
                                                    [NSDate date].timeIntervalSince1970 *
                                                    1000000.0))};
                            }
                        }
                        CGColorSpaceRelease(cs);
                    }
                    CGImageRelease(img);
                    @synchronized ([NSDate class]) {
                        g_stat_capture_ms +=
                            -[capStart timeIntervalSinceNow] * 1000.0;
                        g_stat_captures++;
                    }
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
            if (!g_minimized_windows) g_minimized_windows = [NSMutableSet set];
            if (![g_minimized_windows containsObject:known]) {
                AXUIElementRef minWin = ax_find_minimized_window(wid);
                if (minWin) {
                    CFRelease(minWin);
                    [g_minimized_windows addObject:known];
                    [current addObject:known]; // stays known, not destroyed
                    [g_desc_cache removeObjectForKey:known];
                    [g_prev_frames removeObjectForKey:known];
                    [g_prev_dims removeObjectForKey:known];
#if LSM_HAVE_SCK
                    stop_window_stream(known);
#endif
                    NSRect r = (g_normal_bounds[known] ?: g_window_bounds[known]).rectValue;
                    NSString *t = g_window_titles[known] ?: @"";
                    const char *tUtf8 = t.UTF8String ?: "";
                    uint16_t tLen = (uint16_t)strnlen(tUtf8, 512);
                    LsmWindowDescriptor desc = {0};
                    desc.window_id = wid;
                    desc.pid = (uint32_t)g_window_pids[known].intValue;
                    desc.style_flags = 0x7;
                    desc.x = (int32_t)r.origin.x; desc.y = (int32_t)r.origin.y;
                    desc.width = (int32_t)r.size.width;
                    desc.height = (int32_t)r.size.height;
                    desc.scale_factor = g_capture_density;
                    desc.visible = 0; // guest-minimized: host keeps taskbar icon
                    desc.title_len = tLen;
                    NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(desc) + tLen];
                    [buf appendBytes:&desc length:sizeof(desc)];
                    if (tLen > 0) [buf appendBytes:tUtf8 length:tLen];
                    send_frame(fd, 2 /* Window */, 0x0102 /* WindowUpdated */,
                               buf.bytes, (uint32_t)buf.length);
                    NSLog(@"[lsm-guest-agent] window minimized wid=%llu", wid);
                    continue;
                }
            } else {
                // Still minimized? App may have quit while minimized;
                // re-check AX (throttled by the enumeration cadence).
                AXUIElementRef minWin = ax_find_minimized_window(wid);
                if (minWin) {
                    CFRelease(minWin);
                    [current addObject:known];
                    continue;
                }
            }
            [g_minimized_windows removeObject:known];
            [g_window_titles removeObjectForKey:known];
            send_frame(fd, 2 /* Window */, 0x0101 /* WindowDestroyed */,
                       &wid, sizeof(wid));
            [g_window_bounds removeObjectForKey:known];
            [g_window_pids removeObjectForKey:known];
            [g_window_layers removeObjectForKey:known];
            if (g_frontmost_wid == wid) g_frontmost_wid = 0;
            [g_prev_frames removeObjectForKey:known];
            [g_prev_dims removeObjectForKey:known];
            [g_desc_cache removeObjectForKey:known];
#if LSM_HAVE_SCK
            stop_window_stream(known);
#endif
            NSLog(@"[lsm-guest-agent] window destroyed wid=%llu", wid);
        }
    }
    [g_known_windows setSet:current];
    if (list) CFRelease(list);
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
            // Only real user input counts for stream-death detection:
            // the host resends capture density periodically, and
            // counting it restarted the stream in a loop at idle.
            if (hdr.type == 0x0120 || hdr.type == 0x0122 ||
                hdr.type == 0x0123 || hdr.type == 0x0124)
                g_last_input_at = CACurrentMediaTime();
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
                // Payload word 2 bit0: force a full frame at the
                // same density (host present-reject storm; its
                // retained frame was cleared by a geometry race
                // and dirty spans alone can never heal it).
                uint32_t flags = hdr.payload_size >= 8
                    ? ((const uint32_t *)payload)[1] : 0;
                if (d >= 1.0f && d <= 2.0f) {
                    BOOL changed = fabsf(d - g_capture_density) > 0.01f;
                    if (changed) {
                        g_capture_density = d;
                        NSLog(@"[lsm-guest-agent] capture density -> %.2f", d);
                    }
                    // Full frame only on a real density change (new
                    // geometry must replace the host retained frame
                    // atomically) or an explicit force. The host's
                    // periodic same-density resend used to clear the
                    // diff base every ~30 s, costing a full-frame
                    // encode/send/decode hitch each time.
                    if (changed || (flags & 1u)) {
                        [g_prev_frames removeAllObjects];
                        [g_prev_dims removeAllObjects];
                    }
                }
            } else if (hdr.type == 0x0127 && hdr.payload_size >= sizeof(uint32_t)) {
                BOOL visible = ((const uint32_t *)payload)[0] != 0;
                if (visible != g_rootless_visible) {
                    g_rootless_visible = visible;
                    NSLog(@"[lsm-guest-agent] rootless visible -> %d", visible);
                    if (visible) {
                        // Re-announce every window with a full frame:
                        // host surfaces were destroyed while hidden.
                        [g_desc_cache removeAllObjects];
                        [g_prev_frames removeAllObjects];
                        [g_prev_dims removeAllObjects];
                    }
                }
            } else if (hdr.type == 0x0128 && hdr.payload_size >= sizeof(uint32_t)) {
                uint32_t mode = ((const uint32_t *)payload)[0];
                if (mode <= 2) lsm_apply_guest_performance((int)mode);
            } else if (hdr.type == 0x0124 && hdr.payload_size > 0) {
                // InputText: UTF-8 text (host IME commit) as unicode key events.
                NSString *text = [[NSString alloc] initWithBytes:payload
                    length:hdr.payload_size encoding:NSUTF8StringEncoding];
                // CGEventKeyboardSetUnicodeString caps at 64 UniChars;
                // split long IME commits instead of truncating them.
                for (NSUInteger off = 0; off < text.length; off += 64) {
                    UniChar buf[64];
                    NSUInteger n = MIN(text.length - off, (NSUInteger)64);
                    [text getCharacters:buf range:NSMakeRange(off, n)];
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
                NSURL *url = nil;
                if ([appPath hasPrefix:@"/"]) {
                    url = [NSURL fileURLWithPath:appPath];
                } else if (lines.firstObject.length > 0) {
                    url = [[NSWorkspace sharedWorkspace]
                        URLForApplicationWithBundleIdentifier:lines.firstObject];
                }
                if (url) {
#if LSM_LEGACY_AGENT
                    [[NSWorkspace sharedWorkspace] launchApplicationAtURL:url
                        options:NSWorkspaceLaunchDefault
                        configuration:@{} error:nil];
#else
                    [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                                          configuration:[NSWorkspaceOpenConfiguration configuration]
                                                      completionHandler:nil];
#endif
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
        lsm_start_windowmanager_watch();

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
        if (pipe(g_wake_pipe) == 0) {
            fcntl(g_wake_pipe[0], F_SETFL, O_NONBLOCK);
            fcntl(g_wake_pipe[1], F_SETFL, O_NONBLOCK);
            fcntl(g_wake_pipe[0], F_SETFD, FD_CLOEXEC);
            fcntl(g_wake_pipe[1], F_SETFD, FD_CLOEXEC);
        } else {
            g_wake_pipe[0] = g_wake_pipe[1] = -1;
        }

        while (1) {
            int client = accept(listen_fd, NULL, NULL);
            if (client < 0) continue;
            int one = 1;
            setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            // A restarted host daemon leaves a half-dead socket: sends
            // buffer silently and the agent never accepts the new
            // connection. Keepalive + send-failure break fix that.
            setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
            int keepIdle = 5;
            setsockopt(client, IPPROTO_TCP, TCP_KEEPALIVE, &keepIdle, sizeof(keepIdle));
            int bufSize = 4 * 1024 * 1024;
            setsockopt(client, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));
            setsockopt(client, SOL_SOCKET, SO_RCVBUF, &bufSize, sizeof(bufSize));
            NSLog(@"[lsm-guest-agent] Host connected.");
            // A restarted host daemon has no window state: clear the
            // descriptor cache so every window is re-announced, or
            // rootless windows stay missing until they change.
            [g_desc_cache removeAllObjects];
            [g_known_windows removeAllObjects];
            [g_prev_frames removeAllObjects];
            [g_prev_dims removeAllObjects];

            NSInteger lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
            int lastPerm = -1;
            double lastPermCheckAt = 0, lastStatsSentAt = 0;
            while (1) {
                @autoreleasepool {
                    // Report Screen Recording permission state; the user
                    // grants it in macOS Settings. Never request or bypass.
                    // Time-based: re-check every 5 s (the old tick % 300
                    // assumed 16.7 ms ticks and checked ~3x more often),
                    // and send GuestStats every 1 s carrying cumulative
                    // complete/coalesced/sent counters so the host API
                    // can measure each pipeline stage's rate by delta.
                    double nowMedia0 = CACurrentMediaTime();
                    if (nowMedia0 - lastPermCheckAt >= 5.0) {
                        lastPermCheckAt = nowMedia0;
                        int ax = AXIsProcessTrusted() ? 1 : 0;
#if LSM_LEGACY_AGENT
                        // ScreenCapture TCC arrived in 10.15 and the
                        // preflight calls with it. Below that window
                        // capture needs no grant; event posting is
                        // governed by Accessibility (10.9+). On
                        // 10.15..13.x the legacy binary still runs, so
                        // resolve the preflight calls at runtime:
                        // Ventura measured frames=0 under a denied
                        // grant while a fixed "granted" hid it.
                        typedef int (*LsmPreflightFn)(void);
                        static LsmPreflightFn preflightCapture = NULL;
                        static LsmPreflightFn preflightPost = NULL;
                        static int preflightResolved = 0;
                        if (!preflightResolved) {
                            preflightResolved = 1;
                            preflightCapture = (LsmPreflightFn)dlsym(
                                RTLD_DEFAULT, "CGPreflightScreenCaptureAccess");
                            preflightPost = (LsmPreflightFn)dlsym(
                                RTLD_DEFAULT, "CGPreflightPostEventAccess");
                        }
                        int granted = preflightCapture ? preflightCapture() : 1;
                        int post = preflightPost ? preflightPost() : ax;
#else
                        int granted = CGPreflightScreenCaptureAccess() ? 1 : 0;
                        int post = CGPreflightPostEventAccess() ? 1 : 0;
#endif
                        lastPerm = granted | (ax << 1) | (post << 2);
                    }
                    if (lastPerm >= 0 && nowMedia0 - lastStatsSentAt >= 1.0) {
                        lastStatsSentAt = nowMedia0;
                        uint64_t streamComplete = 0, winComplete = 0;
                        uint64_t coalesced = 0;
#if LSM_HAVE_SCK
                        if (g_focus_stream) {
                            streamComplete = g_focus_stream.frameCount;
                            coalesced += g_focus_stream.coalescedCount;
                        }
                        for (NSNumber *k in g_window_streams) {
                            LsmWindowStream *ws = g_window_streams[k];
                            winComplete += ws.frameCount;
                            coalesced += ws.coalescedCount;
                        }
#endif
                        char msg[640];
                        snprintf(msg, sizeof(msg),
                            "agent_version=%s user=%s screen_recording=%s accessibility=%s post_event=%s rootless_visible=%d"
                            " stream_complete=%llu win_complete=%llu coalesced=%llu sent=%llu"
                            " dirty_rect_seen=%llu dirty_rect_full=%llu dirty_rect_used=%llu dirty_rect_rows=%llu dirty_rect_frame_rows=%llu",
                            LSM_AGENT_VERSION,
                            [NSUserName() UTF8String],
                            (lastPerm & 1) ? "granted" : "denied",
                            (lastPerm & 2) ? "granted" : "denied",
                            (lastPerm & 4) ? "granted" : "denied",
                            g_rootless_visible ? 1 : 0,
                            (unsigned long long)streamComplete,
                            (unsigned long long)winComplete,
                            (unsigned long long)coalesced,
                            (unsigned long long)g_frames_sent_total,
                            (unsigned long long)g_dirty_rect_seen_total,
                            (unsigned long long)g_dirty_rect_full_total,
                            (unsigned long long)g_dirty_rect_used_total,
                            (unsigned long long)g_dirty_rect_rows_total,
                            (unsigned long long)g_dirty_rect_frame_rows_total);
                        send_frame(client, 1 /* Control */, 0x0017 /* GuestStats */,
                                   msg, (uint32_t)strlen(msg));
                    }
                    if (!drain_input(client, &lastPasteboardCount)) break;
                    g_send_failed = NO;
                    sync_visible_windows(client);
                    if (g_send_failed) break; // host gone; accept anew

                    // Sync macOS clipboard -> host, checked at most
                    // every 250 ms: changeCount every sync tick is
                    // pasteboard-server traffic on the frame path
                    // for a change the user makes by hand.
                    static double lastClipboardCheck = 0;
                    double nowMedia = CACurrentMediaTime();
                    if (nowMedia - lastClipboardCheck >=
                        (lsm_trigger(@"fps-enum1s") ? 1.0 : 0.25)) {
                        lastClipboardCheck = nowMedia;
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
                    }

                    // Drain all queued input first (clicks/keys must not
                    // queue behind mouse moves), then pace ~60 Hz.
                    if (!drain_input(client, &lastPasteboardCount)) break;
                    fd_set rfds; FD_ZERO(&rfds); FD_SET(client, &rfds);
                    int maxFd = client;
                    if (g_wake_pipe[0] >= 0) {
                        FD_SET(g_wake_pipe[0], &rfds);
                        if (g_wake_pipe[0] > maxFd) maxFd = g_wake_pipe[0];
                    }
                    // Pace the sync loop: at idle it spun at ~400 Hz
                    // burning ~3 vCPUs that WindowServer needs. Input
                    // wakes select immediately, so a longer idle wait
                    // costs no input latency; while frames are flowing
                    // keep the wait at 1 ms for smoothness.
                    BOOL flowing = CACurrentMediaTime() -
                        g_last_frame_sent_at < 0.15;
                    // Under load the next stream frame is already
                    // dirty when this sync finishes; the fixed 1 ms
                    // wait then adds straight onto the frame period
                    // (~3% at 30 fps). Only wait when there is no
                    // frame waiting to process.
                    BOOL frameWaiting = NO;
#if LSM_HAVE_SCK
                    // Recent input, or input-free animation that is
                    // not idle-throttled: when throttled, dirty stays
                    // set by design and skipping the wait would spin
                    // the loop at idle.
                    if (CACurrentMediaTime() - g_last_input_at < 0.5 ||
                        !stream_process_throttled()) {
                        if (g_focus_stream) {
                            @synchronized (g_focus_stream) {
                                frameWaiting = g_focus_stream.dirty;
                            }
                        }
                        if (!frameWaiting) {
                            for (NSNumber *key in g_window_streams) {
                                LsmWindowStream *ws = g_window_streams[key];
                                // Unfocused dirty frames wait out
                                // their 100 ms process gate by
                                // design; counting them here spun
                                // the sync loop at ~4600 ticks/s.
                                if (!ws.highRate) continue;
                                @synchronized (ws) {
                                    if (ws.dirty) frameWaiting = YES;
                                }
                                if (frameWaiting) break;
                            }
                        }
                    }
#endif
                    // Desktop mode: no capture at all, so the tick
                    // only services host commands (select wakes on
                    // socket input immediately), the 250 ms
                    // clipboard check and the 1 s stats. Pacing at
                    // 8 ms spun ~45-125 ticks/s of pure overhead in
                    // the guest (measured 2026-12-22).
                    struct timeval tv = {0, frameWaiting ? 0
                                                  : (!g_rootless_visible ? 250000
                                                     : (flowing ? 1000 : 8000))};
                    // SCK complete callbacks write to the wake
                    // pipe, so this returns the moment a frame
                    // lands instead of after the pacing wait.
                    select(maxFd + 1, &rfds, NULL, NULL, &tv);
                    if (g_wake_pipe[0] >= 0 &&
                        FD_ISSET(g_wake_pipe[0], &rfds)) {
                        char drain[256];
                        while (read(g_wake_pipe[0], drain,
                                    sizeof(drain)) > 0) {}
                    }
                }
            }
            close(client);
            [g_prev_frames removeAllObjects];
            [g_prev_dims removeAllObjects];
            NSLog(@"[lsm-guest-agent] Host disconnected.");
        }
    }
    return 0;
}
