# maliwddm's RK3588 HDMI arithmetic (drivers/maliwddm/rk3588_hdmi_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

rk3588-host: test.c ../../drivers/maliwddm/rk3588_hdmi_calc.h ../../drivers/maliwddm/dual_calc.h ../../drivers/maliwddm/hdmi_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: rk3588-host
	./rk3588-host

clean:
	rm -f rk3588-host
