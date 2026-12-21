# The UMD's video backend (video/vdec.c) and the register builders with the
# fake decoder, on the host: every codec's test stream, the register files
# compared with vdpu383test --dxva-only's (reglog.md5, README.md). `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -pthread

V = ../../video
L = $(V)/vdpu383/lib
P = ../../tools/windows/vdectest
D = ../data

LIB = $(L)/vdpu383_h264.c $(L)/vdpu381_h264.c $(L)/vdpu381_hevc.c $(L)/vdpu381_vp9.c $(L)/vdpu383_cabac.c $(L)/vdpu383_hevc.c $(L)/vdpu383_hevc_cabac.c \
      $(L)/vdpu383_vp9.c $(L)/vdpu383_vp9_probs.c $(L)/vdpu383_av1.c $(L)/vdpu383_av1_cdf.c \
      $(L)/vpu981_av1.c $(L)/vpu981_av1_cdf.c
PARSE = $(P)/h264parse.c $(P)/hevcparse.c $(P)/vp9parse.c $(P)/av1parse.c $(P)/md5.c

vdec-host: test.c fakekmd.c fakekmd.h $(V)/vdec.c $(V)/vdec.h $(V)/vdec_kmd.h $(V)/vdpu383/vdpu383_check.h $(LIB) $(PARSE)
	$(CC) $(CFLAGS) -o $@ test.c fakekmd.c $(V)/vdec.c $(LIB) $(PARSE)

# reglog.md5: one line per run, "stream frames md5 [options]".
run: vdec-host
	@echo "== --nv15"; ./vdec-host --nv15
	@set -e; grep -v '^#' reglog.md5 | while read s f m o; do \
	  echo "== $$s $$o"; ./vdec-host $(D)/$$s --frames $$f --reglog-md5 $$m $$o --log reglog-$$s.txt; \
	done
	@# zero copy (V3b): the same streams into a texture of the test's (not
	@# the RK3588 AV1 decoder's lines, --ip 981: no zero copy there yet)
	@set -e; grep -v '^#' reglog.md5 | while read s f m o; do \
	  case "$$o" in *981*) continue;; esac; \
	  echo "== $$s $$o --zero-copy"; ./vdec-host $(D)/$$s --frames $$f $$o --zero-copy --log zc-$$s.txt; \
	done
	@# a refused import asked again later, with a new export (video/vdec.c import_get)
	@# (10 bit is never decoded into a texture: no import to refuse)
	@set -e; grep -v '^#' reglog.md5 | grep -v -- '--ten-bit' | while read s f m o; do \
	  case "$$o" in *981*) continue;; esac; \
	  echo "== $$s $$o --zero-copy --import-fail 1"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --zero-copy --import-fail 1 --log zf-$$s.txt; \
	done
	@# textures with exactly the picture's rows rounded to 8 (Chromium's 1080)
	@set -e; grep -v '^#' reglog.md5 | while read s f m o; do \
	  case "$$o" in *981*) continue;; esac; \
	  echo "== $$s $$o --zero-copy --tex-rows-align 8"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --zero-copy --tex-rows-align 8 --log zr-$$s.txt; \
	done
	@# through maliwddm (C2): the same register files, then the refusals;
	@# zero copy, and an eviction while imported
	@set -e; grep -v '^#' reglog.md5 | while read s f m o; do \
	  echo "== $$s $$o --kmd"; \
	  ./vdec-host $(D)/$$s --frames $$f --reglog-md5 $$m $$o --kmd --log kmd-$$s.txt; \
	  case "$$o" in *981*) continue;; esac; \
	  case "$$o" in *--ten-bit*) echo "== $$s $$o --kmd --zero-copy"; \
	    ./vdec-host $(D)/$$s --frames $$f $$o --kmd --zero-copy --log kzc-$$s.txt; continue;; esac; \
	  echo "== $$s $$o --kmd --zero-copy --revoke-at 3"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --kmd --zero-copy --revoke-at 3 --log kzc-$$s.txt; \
	done

	@# queued pictures (D3D10UMD_VDEC_ASYNC): H.264 into a texture through the
	@# KMD goes to the backend's worker; the same register files, an eviction
	@# while queued
	@set -e; grep -v '^#' reglog.md5 | while read s f m o; do \
	  case "$$o" in *981*) continue;; esac; \
	  echo "== $$s $$o --zero-copy --async"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --zero-copy --async --log za-$$s.txt; \
	  echo "== $$s $$o --kmd --zero-copy --async"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --kmd --zero-copy --async --log ka-$$s.txt; \
	  case "$$o" in *--ten-bit*) continue;; esac; \
	  echo "== $$s $$o --kmd --zero-copy --async --revoke-at 3"; \
	  ./vdec-host $(D)/$$s --frames $$f $$o --kmd --zero-copy --async --revoke-at 3 --log kar-$$s.txt; \
	done

clean:
	rm -f vdec-host reglog-*.txt zc-*.txt zf-*.txt zr-*.txt kmd-*.txt kzc-*.txt ka-*.txt kar-*.txt za-*.txt vdec-host-reglog.txt
