CC = clang
CFLAGS = -O2 -Wall -fobjc-arc
MODERN_FRAMEWORKS = -framework Foundation -framework AppKit -framework ApplicationServices -framework CoreGraphics -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework QuartzCore -lz -lcompression
LEGACY_FRAMEWORKS = -framework Foundation -framework AppKit -framework ApplicationServices -framework CoreGraphics -framework QuartzCore -lz -lcompression

all: lsm-guest-agent lsm-guest-agent-legacy

# Modern flavor: macOS 14+ (ScreenCaptureKit streams).
lsm-guest-agent: lsm_guest_agent.m
	$(CC) $(CFLAGS) -mmacosx-version-min=14.0 lsm_guest_agent.m -o lsm-guest-agent $(MODERN_FRAMEWORKS)

# Legacy flavor: one binary for macOS 10.11..13.x. No ScreenCaptureKit;
# per-window capture uses CGWindowListCreateImage polling. Same protocol.
lsm-guest-agent-legacy: lsm_guest_agent.m
	$(CC) $(CFLAGS) -DLSM_LEGACY_AGENT=1 -mmacosx-version-min=10.11 lsm_guest_agent.m -o lsm-guest-agent-legacy $(LEGACY_FRAMEWORKS)

clean:
	rm -f lsm-guest-agent lsm-guest-agent-legacy
