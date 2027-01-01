CC = clang
CFLAGS = -std=c11 -Wall -Wextra -O2 -g -Icore -Ihost -Idevices -Iboard
B = build

CORE_OBJ = $(B)/classify.o $(B)/operands.o $(B)/translate.o $(B)/dispatch.o \
           $(B)/mmu.o $(B)/memop.o $(B)/exception.o $(B)/sysreg.o $(B)/machine.o
DEV_OBJ  = $(B)/gicv3.o $(B)/timer.o $(B)/pl011.o $(B)/pl031.o $(B)/pcie.o \
           $(B)/virtio.o $(B)/virtio_blk.o $(B)/virtio_net.o $(B)/virtio_balloon.o
BOARD_OBJ = $(B)/fdt.o $(B)/linux_board.o
HOST_OBJ  = $(B)/jit_region.o $(B)/enter.o $(B)/disk.o $(B)/net_nat.o $(B)/svm_runtime.o

all: $(B)/swiftvm $(B)/test_fdt

$(B):
	mkdir -p $(B)

# mmu.c MUST be compiled with -mgeneral-regs-only so hv_tlb_refill never clobbers guest NEON registers.
$(B)/mmu.o: core/mmu.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -mgeneral-regs-only -c $< -o $@

$(B)/%.o: core/%.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/%.o: devices/%.c devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/%.o: board/%.c board/*.h devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/%.o: host/%.c host/*.h board/*.h devices/*.h core/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/enter.o: host/enter.S | $(B)
	$(CC) -c $< -o $@

$(B)/swiftvm: host/main.c $(CORE_OBJ) $(DEV_OBJ) $(BOARD_OBJ) $(HOST_OBJ)
	$(CC) $(CFLAGS) $^ -lpthread -o $@

$(B)/test_fdt: tests/test_fdt.c $(B)/fdt.o | $(B)
	$(CC) $(CFLAGS) $^ -o $@

test-fdt: $(B)/test_fdt
	$(B)/test_fdt

$(B)/test_net_nat: tests/test_net_nat.c $(B)/net_nat.o | $(B)
	$(CC) $(CFLAGS) $^ -lpthread -o $@

test-net: $(B)/test_net_nat
	$(B)/test_net_nat

smoke-test: $(B)/swiftvm
	python3 tests/make_smoke_image.py $(B)/smoke_Image
	@OUT=$$($(B)/swiftvm --kernel $(B)/smoke_Image --ram 64 --cpus 1 2>&1); \
	echo "$$OUT"; \
	echo "$$OUT" | grep -q "SWIFTVM_OK" || (echo "smoke-test FAILED: missing SWIFTVM_OK" && exit 1); \
	echo "smoke-test: PASS"

# ---- iOS static library: build/ios/libswiftvm.a ----
IOS_SDK = $(shell xcrun --sdk iphoneos --show-sdk-path)
IOS_CC = xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0 -isysroot $(IOS_SDK)
IOS_CFLAGS = -std=c11 -Wall -Wextra -O2 -g -Icore -Ihost -Idevices -Iboard
IB = build/ios

IOS_C_SRC = $(wildcard core/*.c) $(wildcard devices/*.c) $(wildcard board/*.c) \
            host/jit_region.c host/disk.c host/net_nat.c host/svm_runtime.c
IOS_OBJ = $(patsubst %.c,$(IB)/%.o,$(IOS_C_SRC)) $(IB)/host/enter.o

$(IB)/core/mmu.o: core/mmu.c core/*.h host/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -mgeneral-regs-only -c $< -o $@

$(IB)/%.o: %.c core/*.h host/*.h devices/*.h board/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -c $< -o $@

$(IB)/host/enter.o: host/enter.S
	@mkdir -p $(dir $@)
	$(IOS_CC) -c $< -o $@

$(IB)/libswiftvm.a: $(IOS_OBJ)
	rm -f $@
	xcrun --sdk iphoneos libtool -static -o $@ $(IOS_OBJ)

ios-lib: $(IB)/libswiftvm.a

clean:
	rm -rf $(B)

.PHONY: all test-fdt test-net smoke-test ios-lib clean
