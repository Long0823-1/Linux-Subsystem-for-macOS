CC = clang
CFLAGS = -O2 -Wall -fobjc-arc
FRAMEWORKS = -framework Foundation -framework AppKit -framework CoreGraphics -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework QuartzCore -lz -lcompression

all: lsm-guest-agent

lsm-guest-agent: lsm_guest_agent.m
	$(CC) $(CFLAGS) lsm_guest_agent.m -o lsm-guest-agent $(FRAMEWORKS)

clean:
	rm -f lsm-guest-agent
