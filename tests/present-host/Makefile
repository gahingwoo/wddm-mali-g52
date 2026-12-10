# maliwddm's in-place window present (drivers/maliwddm/present_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

present-host: test.c ../../drivers/maliwddm/present_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: present-host
	./present-host

clean:
	rm -f present-host
