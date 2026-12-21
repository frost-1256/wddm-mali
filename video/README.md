# video/: the user-mode driver's VDPU383 backend

Built into maliumd (mesa-patches 0078 and 0081; mesa.yml copies this
directory to `src/gallium/frontends/d3d10umd/video`). The design and the
board test are in [docs/VIDEO-DECODE.md](../docs/VIDEO-DECODE.md).

- `vdec.c`, `vdec.h`: DXVA H.264, HEVC Main, VP9 profile 0 and AV1 Main
  (8 bit) pictures, and on the RK3588's VDPU381 HEVC Main 10 and VP9
  profile 2 (NV15 surfaces at MPP's pitch, unpacked to P010 by
  `vdec_picture_to_p010`) decoded through vdpu383.sys's bring-up interface, one
  decoder surface per DXVA surface index; each call an escape to maliwddm
  (`vdec_kmd.h`, docs/CHROMIUM-VIDEO.md C2), or straight to the device when
  that path is off; a fake decoder for CI
  (`D3D10UMD_VDEC_FAKE=1`); a register log (`D3D10UMD_VDEC_REGLOG=<file>`)
  that tests/vdec-host and mesa.yml compare with vdpu383test's.
- `vdec_kmd.h`: the escape (`MW_ESCAPE_VDEC_CALL`) and the check maliwddm
  makes of it (`drivers/maliwddm/vdecproxy.c`).
- `vdpu383/`: copied unchanged from
  [woa-rockchip](https://github.com/gahingwoo/woa-rockchip) at c89b79d (AV1
  frame_refs[i].Index read as a slot; interface version 3, imports);
  `vdpu383_ioctl.h` and `vdpu383_check.h` (interface 4, sessions) at
  41e5de1 (woa-rockchip `drivers/video/vdpu383/lib`, `vdpu383_ioctl.h`, `vdpu383_check.h`
  and `vdpu383_import.h`:
  the driver maps buffers through the decoder's IOMMU by default, and with
  version 3 imports the pages of a maliwddm allocation for zero copy;
  `vdpu383_import.h` is the kernel interface maliwddm's vdecexport.c
  implements). H.264 and HEVC are the builders that
  decoded conformance streams bit-exact on the JLCLab (LCKFB) TaishanPi 3M (2026-11-24,
  2026-11-25); VP9 and AV1 have not run on the board. The RK3588's
  VDPU381 files (`lib/vdpu381_h264.*`, the shared RPS packer in
  `lib/vdpu383_h264.*`, interface 5 with `VDPU383_INFO.ip`, the VDPU381
  address check) are from woa-rockchip 07798c3; vdec.c picks the VDPU381
  builder when the driver reports ip 381. HEVC Main and VP9 profile 0
  for the VDPU381 (`lib/vdpu381_hevc.*`, `lib/vdpu381_vp9.*`), the shared
  HEVC RPS table writer and `vdpu383_ioctl.h` (interface 6) are from
  woa-rockchip d873c83; their 10-bit (Main 10, profile 2) versions and
  `lib/v38x_nv15.h` (MPP's NV15 pitch, NV15 to P010) from 6554919. The
  RK3588 AV1 decoder's builder (`lib/vpu981_av1*`, ported from mainline's
  rockchip_vpu981_hw_av1_dec.c, reference rows rounded up to 128 bits as
  MPP: `v981_av1_ref_row_bytes()`), `vdpu383_ioctl.h` (interface 7, ip 981,
  `\\.\VPU981`) and `vdpu383_check.h` (its register and address check)
  are from woa-rockchip 2744c52 (every file of `vdpu383/` equals that
  tree); vdec.c sends AV1 there on the RK3588. Keep the files
  identical to that tree; sha256 at the copy:

```
27bd92dc0dc14c883c9ed948dab5f1ce671722f4a9c6bf244a53e9a1aa75e76a  lib/v383_dxva.h
7ff68fd43d3effd1c69029eef754a1baeef7a5cb99513dfeb6267b058b923c3c  lib/v383_dxva_hevc.h
64b298485553a076048155f49d963c850e12feec9b923c7cbc00324dfd2544d6  lib/v383_dxva_vp9.h
ff8de91ad7402abd08b56c62e2af945d73e45a7791b933a781d02df880a8fa7d  lib/v383_dxva_av1.h
4e47c806077d5a3a24a0e0faada649c34434818190b50140b2ae1cb9b74cac26  lib/vdpu383_h264.c
baf596eba17a517edbef76f750922ddaa4fb26218be46999a407d0bb25412f8a  lib/vdpu383_h264.h
1d21ea87602d54e3e4f231ab90b5f068b751bb2353dd0a0f73116f70d8961549  lib/vdpu381_h264.c
9dda3a6ad6780822d95e53ebcdbefd1623a945ddfb5a231ee94a3864489c1512  lib/vdpu381_h264.h
69f4b252099e77da6336c0fbd9319637d5d94508116408f4954dfb8e4ffaf113  lib/vdpu381_vp9.h
cf24326cee6393f6622351da2277e9afe120cefbab530ec9d4213463d5bb4055  lib/vdpu381_vp9.c
7a7e614c8f3f1327e09988136cb3b4dcd4b2e1b981611c652e277dd822392ebf  lib/vdpu381_hevc.h
b0f11e30ce3be64ce3eccb2197d2262302206d28791e58766abc350528fc1bdc  lib/vdpu381_hevc.c
d9b3260b794d11ac0c0458a5f58195da81fe1e8300a34ecc5d22eafff0172029  lib/v38x_nv15.h
2b008ae34c932bdd3c92eb66da7931ea4c69a9962f3e8c8cbedc57fc6a2861ed  lib/vdpu383_cabac.c
467549c6070ab54b075e8bae97280db958c542de2ff0eb7a23c46eb1300e803a  lib/vdpu383_hevc.c
8655afacb2ebaa4b103f5deb93ff2e458ebb3afa066478ba43b00f9c81c1d6ba  lib/vdpu383_hevc.h
e55453b5b7769294f5180fc1893a7442c92fc8685fc0853166daf6aa50f4a89c  lib/vdpu383_hevc_cabac.c
c383fb96f8e9f1a0b6fcd026e344789a017e21e3872323d2683c95952a2d1613  lib/vdpu383_vp9.c
58469fc5a6037c6dd0300256ef4731db841078798ac93f5913205812b59e0dc4  lib/vdpu383_vp9.h
e0e62f53651b80e9009b41df1e83958067f84cd3b0ded9ef6afaf00d3d698568  lib/vdpu383_vp9_probs.c
10eca42edffed73a2869bbbf57f1732d353742ba9a341829d8313d0f1eebc007  lib/vdpu383_av1.c
81d91d1a583f3a8f336f9d81051fc49c27141b4e8e26f3f590a7e99e5d633681  lib/vdpu383_av1.h
a4294a22a13b5fa5eadbd1ab5ec8452a7a89e6937bf318a72d7f1abb0a9976d2  lib/vdpu383_av1_cdf.c
aaba6915fd2a82b607cdffce7f3dae9f73c206239e325e6a07558f8bed1e44f0  lib/vpu981_av1.c
75d1d62a05112b19a667bd55c0fbe533da1e5dbf58cf37415f79aeeadfcdca4d  lib/vpu981_av1.h
eb608a3d7a834bded9899e55bd69cf18a35eb9392a2fa0d5e7dde82d0e01fecb  lib/vpu981_av1_cdf.c
b9e25833c2fd27dca7b3b8eeeab9bac5bb0f0c9c13e8262e6b3055f3e91a2c41  lib/vpu981_av1_cdf.h
f5046dd88aa77f67d742c84ffcb1656650c8aae9ad789df129afcae338be8d6f  lib/vpu981_av1_regs.h
27ba85c115ecf370f5ce19b2ce93d75e631792f46d918cdf7e0501f8bfe9c25d  vdpu383_ioctl.h
143a115bfd8b2faae297711512e9572948964ef483ce5cb6ec72781dfc93957a  vdpu383_check.h
fa934aab5719c7271eab227328871a62f1f8f735fb50560fc46d5cdb4c362760  vdpu383_import.h
```

## Licences of the copied files

Everything here is GPL-2.0-only as a whole. Code that came from elsewhere,
and the licence option it is used under (as woa-rockchip's THIRD_PARTY.md
states it):

| File | From | Licence |
|---|---|---|
| `lib/vdpu383_cabac.c`, `lib/vdpu383_hevc_cabac.c` (tables) | Rockchip MPP | Apache-2.0 OR MIT (file header), used as MIT |
| `lib/vdpu383_h264.c`, `lib/vdpu383_hevc.c` (register layouts) | ported from Rockchip MPP, mpp/hal/rkdec h264d, h265d | Apache-2.0 OR MIT, used as MIT; the file GPL-2.0-only |
| `lib/vdpu383_vp9.c` (registers, buffer handling) | ported from MPP hal_vp9d_vdpu383.c | Apache-2.0 OR MIT, used as MIT; the file GPL-2.0-only. The bit layouts follow MPP's hal_vp9d_com.c (Apache-2.0 only), of which no code is copied |
| `lib/vdpu383_vp9_probs.c` (probability tables) | mainline Linux v4l2-vp9.c, Collabora (values from libvpx) | GPL-2.0 |
| `lib/vdpu383_av1.c` (registers, global record, buffer handling) | ported from MPP hal_av1d_vdpu383.c, hal_av1d_com.c, codec/dec/av1 | Apache-2.0 OR MIT, used as MIT; the file GPL-2.0-only |
| `lib/vdpu383_av1_cdf.c` (default CDFs) | MPP hal_av1d_com.c | Apache-2.0 OR MIT, used as MIT; the file GPL-2.0-only |
| `lib/vdpu381_vp9.c` (compressed header reader, registers) | ported from MPP vp9d_codec.c and hal_vp9d_vdpu381.c | Apache-2.0 OR MIT, used as MIT; the file GPL-2.0-only. The delta record follows MPP's hal_vp9d_com.c (Apache-2.0 only), written fresh |
| `lib/vpu981_av1.c`, `lib/vpu981_av1_regs.h`, `lib/vpu981_av1_cdf.h` (RK3588 AV1 decoder) | ported from mainline Linux drivers/media/platform/verisilicon, Collabora | GPL-2.0-only |
| `lib/vpu981_av1_cdf.c` (default CDF tables) | mainline Linux rockchip_av1_entropymode.c, Alliance for Open Media | BSD-2-Clause |
| the rest of `lib/`, `vdpu383_ioctl.h`, `vdpu383_check.h` | written for woa-rockchip | GPL-2.0-only |

## The parsers and test streams

`tools/windows/vdectest/h264parse.*`, `hevcparse.*`, `vp9parse.*`,
`av1parse.*` and `md5.*` are vdpu383test's (woa-rockchip
`tools/vdpu383test`, the same commit), with the include paths changed.

Test streams in `tests/data`, FFmpeg's `testsrc` (FFmpeg 6.1.1), each
frame's I420 output (`ffmpeg -i F -autoscale 0 -f rawvideo -pix_fmt
yuv420p`) with the md5 vdectest prints as `output md5`:

| File | sha256 | Made with | Output md5 |
|---|---|---|---|
| `testsrc-176x144-high.264` | `4889b443...` | `-c:v libx264 -profile:v high -preset medium -bf 2 -g 12 -x264-params keyint=12:min-keyint=12:scenecut=0 -bsf:v h264_mp4toannexb -f h264`, 12 frames | `28b5ac0bb9dbb31571f6692a27b3d31a` |
| `testsrc-176x144-main.hevc` | `ce4c271a...` | `-c:v libx265 -preset medium -x265-params keyint=12:min-keyint=12:scenecut=0:bframes=3:b-adapt=0:b-pyramid=1 -f hevc`, 12 frames (I, P, B, referenced B) | `10f8ca257adc8a71cd23d34050735b1c` |
| `testsrc-176x144-p0.ivf` | `157fbee0...` | `-c:v libvpx-vp9 -b:v 200k -g 12 -auto-alt-ref 1 -lag-in-frames 8 -f ivf`, 12 frames | `58a90238270c1b1cd87f8aabab4563e2` |
| `testsrc-176x144-main10.hevc` | `1cf81820...` | as the Main stream with `-pix_fmt yuv420p10le -profile:v main10` (FFmpeg 6.1.1), 12 frames | `4f690395fb43153844f8d92f61d46aa6` (yuv420p10le) |
| `testsrc-176x144-p2.ivf` | `6c28734c...` | as the profile 0 stream with `-pix_fmt yuv420p10le -profile:v 2`, 12 frames | `1e56b1f80912db63a7b730aad203c092` (yuv420p10le) |
| `testsrc-352x288-10bit.av1.ivf` | `f0db4a03...` | `-pix_fmt yuv420p10le -c:v libaom-av1 -cpu-used 8 -crf 35 -g 12 -tile-columns 1 -tile-rows 0 -row-mt 0 -f ivf` at 352x288, 12 frames shown (13 decoded, 2 tiles); the RK3588 AV1 decoder's 10-bit case | `58f0273c2a90cc22238b45d3628b7554` (yuv420p10le, libdav1d and libaom) |
| `testsrc-352x288-2tiles.av1.ivf` | `21022137...` | `-c:v libaom-av1 -cpu-used 6 -b:v 300k -g 12 -tile-columns 1 -tile-rows 0 -row-mt 0 -f ivf` at 352x288, 12 frames shown (13 decoded, 4 hidden, 3 shown again, 2 tiles) | `b67b6b2e6f33e3ff19a88ee653571362` |

All made with `-f lavfi -i testsrc=size=WxH:rate=25 -frames:v N -pix_fmt yuv420p`.

## Register logs

`tests/vdec-host/reglog.md5` holds, per test stream, the md5 of the
register log vdpu383test writes with `tests/vdec-host/vdpu383test-reglog.patch`
applied (woa-rockchip 6e8299c; every line of the file checked against it):

    vdpu383test --null decode tests/data/STREAM --dxva-only [--av1-synth 1] [--ip 381|981] --reglog log.txt

The log is each register file with its addresses as buffer and offset
(`strm`, `aux`, `rcb`, `colmv0`, `colmv1`, `sN` the surface of DXVA index
N), then an FNV-1a hash of the auxiliary buffer and of the stream bytes the
decoder is told to read. vdec.c writes the same lines. On 2026-11-25 the
two were identical for every 8-bit stream of the kits: 75 HEVC
conformance streams, 215 VP9 test vectors, 21 AV1 streams, the 6 H.264
conformance streams (the 10-bit ones are refused by the UMD on purpose).
