# maliwddm's JobOverlap decision (drivers/maliwddm/overlap_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

overlap-host: test.c ../../drivers/maliwddm/overlap_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: overlap-host
	./overlap-host

clean:
	rm -f overlap-host
