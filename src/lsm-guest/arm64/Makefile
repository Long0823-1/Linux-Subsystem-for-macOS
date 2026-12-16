# Rebuild the prebuilt x86_64 launcher stub (freestanding, cross-built;
# no macOS SDK or guest developer tools needed).
CLANG ?= clang
prebuilt/lsm-arm64-launcher: lsm-arm64-launcher.c
	mkdir -p prebuilt
	$(CLANG) -target x86_64-apple-darwin -fuse-ld=lld -nostdlib \
		-fno-builtin -O2 -Wl,-e,_main -o $@ lsm-arm64-launcher.c
	chmod 755 $@
