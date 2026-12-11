# g610probe's core and malicsf on the host: the real arch10.8 mali_csffw.bin
# against a simulated Mali-G610. `make run FW=path/to/mali_csffw.bin`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter
DRV = ../../drivers/g610probe
CSF = ../../drivers/malicsf
FW ?= mali_csffw.bin

all: g610-host malicsf-host

g610-host: test.c sim.c sim.h $(DRV)/g610_core.c $(DRV)/g610_m2.c $(DRV)/g610_core.h
	$(CC) $(CFLAGS) -I$(DRV) -o $@ test.c sim.c $(DRV)/g610_core.c $(DRV)/g610_m2.c

# The driver's core with the WDK names it needs from mock/ntddk.h.
malicsf-host: kmd_test.c kmd_os.c kmd_os.h sim.c sim.h mock/ntddk.h $(CSF)/*.c $(CSF)/csf.h \
              $(DRV)/g610_core.c $(DRV)/g610_m2.c $(DRV)/g610_core.h ../../include/malikm_ioctl.h
	$(CC) $(CFLAGS) -D_KERNEL_MODE -Imock -I$(DRV) -I../../include -o $@ kmd_test.c kmd_os.c sim.c \
	    $(CSF)/csf_core.c $(CSF)/csf_sched.c $(CSF)/csf_uapi.c $(DRV)/g610_core.c $(DRV)/g610_m2.c

run: all
	./g610-host $(FW)
	./malicsf-host $(FW)

clean:
	rm -f g610-host malicsf-host
