# The shim's allocation list of a render (win32-compat/malikm_wlist.h) on the
# host. `make run` checks it; `make bench` times it, optimised, no sanitizers.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

wlist-host: test.c ../../win32-compat/malikm_wlist.h
	$(CC) $(CFLAGS) -o $@ test.c

wlist-bench: test.c ../../win32-compat/malikm_wlist.h
	$(CC) -O2 -std=gnu11 -Wall -Wextra -Werror -o $@ test.c

run: wlist-host
	./wlist-host

bench: wlist-bench
	./wlist-bench bench

clean:
	rm -f wlist-host wlist-bench
