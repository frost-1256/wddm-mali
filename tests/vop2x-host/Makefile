# maliwddm's VOP2 cursor and gamma arithmetic (drivers/maliwddm/vop2x_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

vop2x-host: test.c ../../drivers/maliwddm/vop2x_calc.h ../../drivers/maliwddm/rk3588_hdmi_calc.h ../../drivers/maliwddm/dual_calc.h ../../drivers/maliwddm/hdmi_calc.h
	$(CC) $(CFLAGS) -o $@ test.c -lm

run: vop2x-host
	./vop2x-host

clean:
	rm -f vop2x-host
