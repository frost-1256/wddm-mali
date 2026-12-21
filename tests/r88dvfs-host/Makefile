# maliwddm's RK3588 GPU clock at run time (drivers/maliwddm/r88dvfs_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

r88dvfs-host: test.c ../../drivers/maliwddm/r88dvfs_calc.h ../../drivers/maliwddm/gpuclk_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: r88dvfs-host
	./r88dvfs-host

clean:
	rm -f r88dvfs-host
