# maliwddm's RK3566/RK3568 display arithmetic (drivers/maliwddm/rk3568_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

rk3568-host: test.c ../../drivers/maliwddm/rk3568_calc.h ../../drivers/maliwddm/dual_calc.h ../../drivers/maliwddm/hdmi_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: rk3568-host
	./rk3568-host

clean:
	rm -f rk3568-host
