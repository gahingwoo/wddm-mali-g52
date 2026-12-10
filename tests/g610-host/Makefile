# g610probe's core on the host: the real arch10.8 mali_csffw.bin against a
# simulated Mali-G610. `make run FW=path/to/mali_csffw.bin`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -I../../drivers/g610probe
DRV = ../../drivers/g610probe
FW ?= mali_csffw.bin

g610-host: test.c sim.c sim.h $(DRV)/g610_core.c $(DRV)/g610_m2.c $(DRV)/g610_core.h
	$(CC) $(CFLAGS) -o $@ test.c sim.c $(DRV)/g610_core.c $(DRV)/g610_m2.c

run: g610-host
	./g610-host $(FW)

clean:
	rm -f g610-host
