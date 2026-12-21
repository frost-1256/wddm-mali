/*
 * cltest: OpenCL on the Mali-G52 and the Mali-G610 (Mesa rusticl on Panfrost,
 * docs/OPENCL.md).
 *
 *   cltest list                    platforms and devices, as clinfo would, short
 *   cltest vecadd [n]              c = a + b on n floats, checked on the CPU
 *   cltest sgemm [n] [iters]       C = A * B, n x n floats, a naive kernel and
 *                                  a 16 x 16 tiled one, checked on the CPU,
 *                                  timed by profiling events (GFLOP/s)
 *   cltest check                   work-item ids over 1D, 2D and 3D ranges with
 *                                  offsets, integer and float arithmetic, local
 *                                  memory and barriers, atomics, byte stores:
 *                                  every result compared with the CPU's
 *   cltest long [ms]               one NDRange that runs about ms milliseconds
 *                                  (default 5000, over Windows' 2 s GPU
 *                                  timeout), a sample of it checked
 *   cltest all                     list, vecadd 1048576, sgemm 256, check
 *
 * Options, before the command:
 *   --platform S   use the first platform whose name or vendor contains S
 *                  (default: any; rusticl's platform is named "rusticl")
 *   --device S     use the first device whose name contains S
 *   --expect S     fail (exit 3) unless the chosen device's name contains S
 *   --no-verify    run and time, but do not compare with the CPU (for the
 *                  emulated kernel driver in CI, which runs no job)
 *
 * Exit codes: 0 pass, 1 wrong results, 2 an OpenCL call failed, 3 no device
 * that matches.
 *
 * SPDX-License-Identifier: GPL-2.0
 */

#define CL_TARGET_OPENCL_VERSION 300
#define CL_USE_DEPRECATED_OPENCL_1_2_APIS
#include <CL/cl.h>
#include <CL/cl_ext.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

static const char *opt_platform, *opt_device, *opt_expect;
static int opt_verify = 1;

static double
now_ms(void)
{
#ifdef _WIN32
   LARGE_INTEGER f, c;
   QueryPerformanceFrequency(&f);
   QueryPerformanceCounter(&c);
   return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
#endif
}

#define CHECK(call)                                                            \
   do {                                                                        \
      cl_int e_ = (call);                                                      \
      if (e_ != CL_SUCCESS) {                                                  \
         fprintf(stderr, "FAIL %s: %d (line %d)\n", #call, (int)e_, __LINE__); \
         return 2;                                                             \
      }                                                                        \
   } while (0)

static void
pinfo(cl_platform_id p, cl_platform_info what, char *buf, size_t n)
{
   buf[0] = 0;
   clGetPlatformInfo(p, what, n, buf, NULL);
}

static void
dinfo_str(cl_device_id d, cl_device_info what, char *buf, size_t n)
{
   buf[0] = 0;
   clGetDeviceInfo(d, what, n, buf, NULL);
}

static cl_ulong
dinfo_ulong(cl_device_id d, cl_device_info what)
{
   cl_ulong v = 0;
   clGetDeviceInfo(d, what, sizeof v, &v, NULL);
   return v;
}

static cl_uint
dinfo_uint(cl_device_id d, cl_device_info what)
{
   cl_uint v = 0;
   clGetDeviceInfo(d, what, sizeof v, &v, NULL);
   return v;
}

static size_t
dinfo_size(cl_device_id d, cl_device_info what)
{
   size_t v = 0;
   clGetDeviceInfo(d, what, sizeof v, &v, NULL);
   return v;
}

static int
cmd_list(void)
{
   cl_uint np = 0;
   cl_int e = clGetPlatformIDs(0, NULL, &np);
   printf("platforms: %u%s\n", np, e == CL_PLATFORM_NOT_FOUND_KHR ? " (none found by the loader)" : "");
   if (e != CL_SUCCESS || np == 0)
      return e == CL_SUCCESS || e == CL_PLATFORM_NOT_FOUND_KHR ? 0 : 2;
   cl_platform_id *ps = calloc(np, sizeof *ps);
   CHECK(clGetPlatformIDs(np, ps, NULL));
   for (cl_uint i = 0; i < np; i++) {
      char name[256], vendor[256], ver[256], ext[4096];
      pinfo(ps[i], CL_PLATFORM_NAME, name, sizeof name);
      pinfo(ps[i], CL_PLATFORM_VENDOR, vendor, sizeof vendor);
      pinfo(ps[i], CL_PLATFORM_VERSION, ver, sizeof ver);
      pinfo(ps[i], CL_PLATFORM_EXTENSIONS, ext, sizeof ext);
      printf("platform %u: %s | %s | %s\n", i, name, vendor, ver);
      printf("  extensions: %s\n", ext);
      cl_uint nd = 0;
      if (clGetDeviceIDs(ps[i], CL_DEVICE_TYPE_ALL, 0, NULL, &nd) != CL_SUCCESS)
         nd = 0;
      printf("  devices: %u\n", nd);
      if (!nd)
         continue;
      cl_device_id *ds = calloc(nd, sizeof *ds);
      CHECK(clGetDeviceIDs(ps[i], CL_DEVICE_TYPE_ALL, nd, ds, NULL));
      for (cl_uint j = 0; j < nd; j++) {
         char dn[256], dv[256], cv[256], drv[256], dext[8192];
         cl_device_type t = 0;
         clGetDeviceInfo(ds[j], CL_DEVICE_TYPE, sizeof t, &t, NULL);
         dinfo_str(ds[j], CL_DEVICE_NAME, dn, sizeof dn);
         dinfo_str(ds[j], CL_DEVICE_VERSION, dv, sizeof dv);
         dinfo_str(ds[j], CL_DEVICE_OPENCL_C_VERSION, cv, sizeof cv);
         dinfo_str(ds[j], CL_DRIVER_VERSION, drv, sizeof drv);
         dinfo_str(ds[j], CL_DEVICE_EXTENSIONS, dext, sizeof dext);
         printf("  device %u: %s (%s)\n", j, dn,
                t & CL_DEVICE_TYPE_GPU ? "GPU" : t & CL_DEVICE_TYPE_CPU ? "CPU" : "other");
         printf("    version: %s | %s | driver %s\n", dv, cv, drv);
         printf("    compute units %u, max clock %u MHz, max work-group %zu\n",
                dinfo_uint(ds[j], CL_DEVICE_MAX_COMPUTE_UNITS),
                dinfo_uint(ds[j], CL_DEVICE_MAX_CLOCK_FREQUENCY),
                dinfo_size(ds[j], CL_DEVICE_MAX_WORK_GROUP_SIZE));
         printf("    global memory %llu MiB, max allocation %llu MiB, local memory %llu KiB\n",
                (unsigned long long)(dinfo_ulong(ds[j], CL_DEVICE_GLOBAL_MEM_SIZE) >> 20),
                (unsigned long long)(dinfo_ulong(ds[j], CL_DEVICE_MAX_MEM_ALLOC_SIZE) >> 20),
                (unsigned long long)(dinfo_ulong(ds[j], CL_DEVICE_LOCAL_MEM_SIZE) >> 10));
         printf("    compiler available %u, images %u, fp64 config 0x%llx, fp16 config 0x%llx\n",
                dinfo_uint(ds[j], CL_DEVICE_COMPILER_AVAILABLE),
                dinfo_uint(ds[j], CL_DEVICE_IMAGE_SUPPORT),
                (unsigned long long)dinfo_ulong(ds[j], CL_DEVICE_DOUBLE_FP_CONFIG),
                (unsigned long long)dinfo_ulong(ds[j], CL_DEVICE_HALF_FP_CONFIG));
         printf("    extensions: %s\n", dext);
      }
      free(ds);
   }
   free(ps);
   return 0;
}

/* The device the tests run on, by --platform and --device. */
static int
pick(cl_platform_id *pp, cl_device_id *dp)
{
   cl_uint np = 0;
   if (clGetPlatformIDs(0, NULL, &np) != CL_SUCCESS || np == 0) {
      fprintf(stderr, "FAIL no OpenCL platform\n");
      return 3;
   }
   cl_platform_id *ps = calloc(np, sizeof *ps);
   clGetPlatformIDs(np, ps, NULL);
   for (cl_uint i = 0; i < np; i++) {
      char name[256], vendor[256];
      pinfo(ps[i], CL_PLATFORM_NAME, name, sizeof name);
      pinfo(ps[i], CL_PLATFORM_VENDOR, vendor, sizeof vendor);
      if (opt_platform && !strstr(name, opt_platform) && !strstr(vendor, opt_platform))
         continue;
      cl_uint nd = 0;
      if (clGetDeviceIDs(ps[i], CL_DEVICE_TYPE_ALL, 0, NULL, &nd) != CL_SUCCESS || !nd)
         continue;
      cl_device_id *ds = calloc(nd, sizeof *ds);
      clGetDeviceIDs(ps[i], CL_DEVICE_TYPE_ALL, nd, ds, NULL);
      for (cl_uint j = 0; j < nd; j++) {
         char dn[256];
         dinfo_str(ds[j], CL_DEVICE_NAME, dn, sizeof dn);
         if (opt_device && !strstr(dn, opt_device))
            continue;
         if (opt_expect && !strstr(dn, opt_expect)) {
            fprintf(stderr, "FAIL device is \"%s\", expected \"%s\"\n", dn, opt_expect);
            free(ds);
            free(ps);
            return 3;
         }
         printf("device: %s (platform %s)\n", dn, name);
         *pp = ps[i];
         *dp = ds[j];
         free(ds);
         free(ps);
         return 0;
      }
      free(ds);
   }
   free(ps);
   fprintf(stderr, "FAIL no device matches\n");
   return 3;
}

static int
build(cl_context ctx, cl_device_id dev, const char *src, cl_program *out)
{
   cl_int e;
   double t0 = now_ms();
   cl_program p = clCreateProgramWithSource(ctx, 1, &src, NULL, &e);
   CHECK(e);
   e = clBuildProgram(p, 1, &dev, "-cl-std=CL1.2", NULL, NULL);
   size_t n = 0;
   clGetProgramBuildInfo(p, dev, CL_PROGRAM_BUILD_LOG, 0, NULL, &n);
   if (n > 2) {
      char *log = malloc(n + 1);
      clGetProgramBuildInfo(p, dev, CL_PROGRAM_BUILD_LOG, n, log, NULL);
      log[n] = 0;
      fprintf(stderr, "build log:\n%s\n", log);
      free(log);
   }
   CHECK(e);
   printf("build: %.1f ms\n", now_ms() - t0);
   *out = p;
   return 0;
}

/* A queue with profiling when the device has it; without, the times come
 * from the host clock (wall) and the events report -1. */
static cl_command_queue
make_queue(cl_context ctx, cl_device_id dev, cl_int *e)
{
   cl_command_queue q = clCreateCommandQueue(ctx, dev, CL_QUEUE_PROFILING_ENABLE, e);
   if (*e == CL_INVALID_QUEUE_PROPERTIES) {
      printf("no profiling queue on this device: timing by the host clock\n");
      q = clCreateCommandQueue(ctx, dev, 0, e);
   }
   return q;
}

static double
event_ms(cl_event ev)
{
   cl_ulong a = 0, b = 0;
   if (clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_START, sizeof a, &a, NULL) != CL_SUCCESS ||
       clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_END, sizeof b, &b, NULL) != CL_SUCCESS ||
       b < a)
      return -1.0;
   return (double)(b - a) / 1e6;
}

static const char *vecadd_src =
   "__kernel void vecadd(__global const float *a, __global const float *b,\n"
   "                     __global float *c, uint n)\n"
   "{\n"
   "   uint i = get_global_id(0);\n"
   "   if (i < n)\n"
   "      c[i] = a[i] + b[i];\n"
   "}\n";

static int
cmd_vecadd(size_t n)
{
   cl_platform_id plat;
   cl_device_id dev;
   int r = pick(&plat, &dev);
   if (r)
      return r;

   cl_int e;
   cl_context ctx = clCreateContext(NULL, 1, &dev, NULL, NULL, &e);
   CHECK(e);
   cl_command_queue q = make_queue(ctx, dev, &e);
   CHECK(e);
   cl_program p;
   if ((r = build(ctx, dev, vecadd_src, &p)))
      return r;
   cl_kernel k = clCreateKernel(p, "vecadd", &e);
   CHECK(e);

   float *a = malloc(n * sizeof(float)), *b = malloc(n * sizeof(float)), *c = malloc(n * sizeof(float));
   for (size_t i = 0; i < n; i++) {
      a[i] = (float)(i % 1000) * 0.5f;
      b[i] = (float)(i % 777) * 0.25f + 1.0f;
      c[i] = -1.0f;
   }
   cl_mem ba = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, n * sizeof(float), a, &e);
   CHECK(e);
   cl_mem bb = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, n * sizeof(float), b, &e);
   CHECK(e);
   cl_mem bc = clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, n * sizeof(float), NULL, &e);
   CHECK(e);
   cl_uint un = (cl_uint)n;
   CHECK(clSetKernelArg(k, 0, sizeof ba, &ba));
   CHECK(clSetKernelArg(k, 1, sizeof bb, &bb));
   CHECK(clSetKernelArg(k, 2, sizeof bc, &bc));
   CHECK(clSetKernelArg(k, 3, sizeof un, &un));
   size_t local = 64, global = (n + local - 1) / local * local;
   cl_event ev;
   double t0 = now_ms();
   CHECK(clEnqueueNDRangeKernel(q, k, 1, NULL, &global, &local, 0, NULL, &ev));
   CHECK(clFinish(q));
   double wall = now_ms() - t0;
   CHECK(clEnqueueReadBuffer(q, bc, CL_TRUE, 0, n * sizeof(float), c, 0, NULL, NULL));
   double gpu = event_ms(ev);
   printf("vecadd n=%zu: kernel %.3f ms (events), %.3f ms (wall, enqueue to finish), %.2f GB/s\n",
          n, gpu, wall, 3.0 * n * sizeof(float) / ((gpu > 0 ? gpu : wall) * 1e6));

   size_t bad = 0;
   if (opt_verify) {
      for (size_t i = 0; i < n; i++) {
         if (c[i] != a[i] + b[i]) {
            if (bad < 5)
               fprintf(stderr, "  c[%zu] = %g, expected %g\n", i, c[i], a[i] + b[i]);
            bad++;
         }
      }
      printf("vecadd: %s (%zu of %zu wrong)\n", bad ? "FAIL" : "PASS", bad, n);
   } else {
      printf("vecadd: not verified (--no-verify)\n");
   }
   clReleaseEvent(ev);
   clReleaseMemObject(ba);
   clReleaseMemObject(bb);
   clReleaseMemObject(bc);
   clReleaseKernel(k);
   clReleaseProgram(p);
   clReleaseCommandQueue(q);
   clReleaseContext(ctx);
   free(a);
   free(b);
   free(c);
   return bad ? 1 : 0;
}

/* Row-major, C = A * B, all n x n. The tiled kernel needs n % 16 == 0. */
static const char *sgemm_src =
   "__kernel void sgemm_naive(__global const float *A, __global const float *B,\n"
   "                          __global float *C, uint n)\n"
   "{\n"
   "   uint col = get_global_id(0), row = get_global_id(1);\n"
   "   float acc = 0.0f;\n"
   "   for (uint k = 0; k < n; k++)\n"
   "      acc += A[row * n + k] * B[k * n + col];\n"
   "   C[row * n + col] = acc;\n"
   "}\n"
   "#define TS 16\n"
   "__kernel __attribute__((reqd_work_group_size(TS, TS, 1)))\n"
   "void sgemm_tiled(__global const float *A, __global const float *B,\n"
   "                 __global float *C, uint n)\n"
   "{\n"
   "   __local float As[TS][TS];\n"
   "   __local float Bs[TS][TS];\n"
   "   uint tx = get_local_id(0), ty = get_local_id(1);\n"
   "   uint col = get_global_id(0), row = get_global_id(1);\n"
   "   float acc = 0.0f;\n"
   "   for (uint t = 0; t < n; t += TS) {\n"
   "      As[ty][tx] = A[row * n + t + tx];\n"
   "      Bs[ty][tx] = B[(t + ty) * n + col];\n"
   "      barrier(CLK_LOCAL_MEM_FENCE);\n"
   "      for (uint k = 0; k < TS; k++)\n"
   "         acc += As[ty][k] * Bs[k][tx];\n"
   "      barrier(CLK_LOCAL_MEM_FENCE);\n"
   "   }\n"
   "   C[row * n + col] = acc;\n"
   "}\n";

static int
cmd_sgemm(size_t n, int iters)
{
   if (n % 16) {
      fprintf(stderr, "sgemm: n must be a multiple of 16\n");
      return 2;
   }
   cl_platform_id plat;
   cl_device_id dev;
   int r = pick(&plat, &dev);
   if (r)
      return r;

   cl_int e;
   cl_context ctx = clCreateContext(NULL, 1, &dev, NULL, NULL, &e);
   CHECK(e);
   cl_command_queue q = make_queue(ctx, dev, &e);
   CHECK(e);
   cl_program p;
   if ((r = build(ctx, dev, sgemm_src, &p)))
      return r;

   size_t nn = n * n;
   float *A = malloc(nn * sizeof(float)), *B = malloc(nn * sizeof(float)), *C = malloc(nn * sizeof(float));
   double *ref = malloc(nn * sizeof(double));
   srand(1234);
   for (size_t i = 0; i < nn; i++) {
      A[i] = (float)(rand() % 2001 - 1000) / 1000.0f;
      B[i] = (float)(rand() % 2001 - 1000) / 1000.0f;
   }
   if (opt_verify) {
      /* Row by row of B, not down its columns: a cache miss per step made
       * n = 1024 take 100 s on the RK3588. */
      double c0 = now_ms();
      memset(ref, 0, nn * sizeof(double));
      for (size_t i = 0; i < n; i++)
         for (size_t k = 0; k < n; k++) {
            const double x = A[i * n + k];
            const float *b = &B[k * n];
            double *o = &ref[i * n];
            for (size_t j = 0; j < n; j++)
               o[j] += x * (double)b[j];
         }
      printf("reference on the CPU: %.0f ms\n", now_ms() - c0);
   }
   cl_mem bA = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, nn * sizeof(float), A, &e);
   CHECK(e);
   cl_mem bB = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, nn * sizeof(float), B, &e);
   CHECK(e);
   cl_mem bC = clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, nn * sizeof(float), NULL, &e);
   CHECK(e);

   static const char *names[2] = { "sgemm_naive", "sgemm_tiled" };
   int fail = 0;
   for (int v = 0; v < 2; v++) {
      cl_kernel k = clCreateKernel(p, names[v], &e);
      CHECK(e);
      cl_uint un = (cl_uint)n;
      CHECK(clSetKernelArg(k, 0, sizeof bA, &bA));
      CHECK(clSetKernelArg(k, 1, sizeof bB, &bB));
      CHECK(clSetKernelArg(k, 2, sizeof bC, &bC));
      CHECK(clSetKernelArg(k, 3, sizeof un, &un));
      size_t global[2] = { n, n }, local[2] = { 16, 16 };
      double best = -1.0, total = 0.0, wall0 = now_ms();
      for (int it = 0; it < iters; it++) {
         cl_event ev;
         CHECK(clEnqueueNDRangeKernel(q, k, 2, NULL, global, local, 0, NULL, &ev));
         CHECK(clWaitForEvents(1, &ev));
         double ms = event_ms(ev);
         if (ms > 0 && (best < 0 || ms < best))
            best = ms;
         total += ms > 0 ? ms : 0;
         clReleaseEvent(ev);
      }
      double wall = (now_ms() - wall0) / iters;
      CHECK(clEnqueueReadBuffer(q, bC, CL_TRUE, 0, nn * sizeof(float), C, 0, NULL, NULL));
      double flop = 2.0 * (double)n * n * n;
      printf("%s n=%zu: best %.3f ms, mean %.3f ms (events), %.3f ms (wall), %.2f GFLOP/s (best)\n",
             names[v], n, best, total / iters, wall, flop / ((best > 0 ? best : wall) * 1e6));
      if (opt_verify) {
         size_t bad = 0;
         double maxerr = 0.0;
         for (size_t i = 0; i < nn; i++) {
            double err = fabs((double)C[i] - ref[i]);
            /* fp32 accumulation of n products of magnitude <= 1 */
            double tol = 1e-5 * (double)n + 1e-4;
            if (err > maxerr)
               maxerr = err;
            if (!(err <= tol)) {
               if (bad < 5)
                  fprintf(stderr, "  C[%zu] = %g, expected %g\n", i, C[i], ref[i]);
               bad++;
            }
         }
         printf("%s: %s (%zu wrong, max error %.3g)\n", names[v], bad ? "FAIL" : "PASS", bad, maxerr);
         fail |= bad != 0;
      }
      memset(C, 0, nn * sizeof(float));
      clReleaseKernel(k);
   }
   if (!opt_verify)
      printf("sgemm: not verified (--no-verify)\n");
   clReleaseMemObject(bA);
   clReleaseMemObject(bB);
   clReleaseMemObject(bC);
   clReleaseProgram(p);
   clReleaseCommandQueue(q);
   clReleaseContext(ctx);
   free(A);
   free(B);
   free(C);
   free(ref);
   return fail;
}

/* ---- check: the CPU computes the same thing ---- */

static const char *check_src =
   "__kernel void ids(__global uint *o, uint w, uint h)\n"
   "{\n"
   "   uint x = get_global_id(0) - get_global_offset(0);\n"
   "   uint y = get_global_id(1) - get_global_offset(1);\n"
   "   uint z = get_global_id(2) - get_global_offset(2);\n"
   "   uint v = get_global_id(0) + 1000u * get_global_id(1) + 1000000u * get_global_id(2);\n"
   "   v = v * 31u + get_group_id(0) + 100u * get_group_id(1) + 10000u * get_group_id(2);\n"
   "   v = v * 31u + get_local_id(0) + 16u * get_local_id(1) + 256u * get_local_id(2);\n"
   "   v = v * 31u + get_num_groups(0) + 7u * get_num_groups(1) + 49u * get_num_groups(2);\n"
   "   v = v * 31u + get_global_size(0) + 3u * get_global_size(1) + 9u * get_global_size(2);\n"
   "   v = v * 31u + get_work_dim();\n"
   "   o[(z * h + y) * w + x] += v;\n"
   "}\n"
   "__kernel void arith(__global const uint *a, __global uint *o)\n"
   "{\n"
   "   uint i = get_global_id(0), x = a[i], y = a[i ^ 1];\n"
   "   uint r = mul_hi(x, y) ^ rotate(x, y & 31u) ^ (x / (y | 1u)) ^ (x % (y | 1u));\n"
   "   r += (uint)((int)x >> (y & 31u)) + popcount(x) + clz(y);\n"
   "   ulong l = (ulong)x * y + 0x123456789ul;\n"
   "   r ^= (uint)(l >> 32) + (uint)l;\n"
   "   o[i] = r;\n"
   "}\n"
   "__kernel void farith(__global const uint *a, __global float *o)\n"
   "{\n"
   "   uint i = get_global_id(0);\n"
   "   float x = (float)(a[i] & 0xffffu), y = (float)(a[i] >> 16) + 1.0f;\n"
   "   o[i] = x / y + sqrt(x) + fma(x, 0.5f, y);\n"
   "}\n"
   "__kernel void scan(__global const uint *a, __global uint *o, __local uint *l)\n"
   "{\n"
   "   uint n = get_local_size(0), i = get_local_id(0), s = 0;\n"
   "   l[i] = a[get_global_id(0)];\n"
   "   barrier(CLK_LOCAL_MEM_FENCE);\n"
   "   for (uint k = 0; k <= i; k++)\n"
   "      s += l[k];\n"
   "   barrier(CLK_LOCAL_MEM_FENCE);\n"
   "   l[n - 1u - i] = s;\n"
   "   barrier(CLK_LOCAL_MEM_FENCE);\n"
   "   o[get_global_id(0)] = l[i];\n"
   "}\n"
   "__kernel void hist(__global const uint *a, volatile __global uint *o)\n"
   "{\n"
   "   uint x = a[get_global_id(0)];\n"
   "   atomic_inc(&o[x & 255u]);\n"
   "   atomic_add(&o[256], x & 0xffu);\n"
   "   atomic_max(&o[257], x);\n"
   "}\n"
   "__kernel void bytes(__global const uint *a, __global uchar *o)\n"
   "{\n"
   "   uint i = get_global_id(0);\n"
   "   o[i] = (uchar)(a[i] >> 11);\n"
   "}\n";

static uint32_t
rnd(uint32_t *s)
{
   *s = *s * 1664525u + 1013904223u;
   return *s ^ (*s >> 15);
}

static uint32_t
c_popcount(uint32_t x)
{
   uint32_t n = 0;
   for (; x; x &= x - 1)
      n++;
   return n;
}

static uint32_t
c_clz(uint32_t x)
{
   uint32_t n = 0;
   for (uint32_t b = 1u << 31; b && !(x & b); b >>= 1)
      n++;
   return n;
}

/* Compare, print PASS or FAIL with the first wrong elements; 1 if wrong. */
static int
judge(const char *name, const uint32_t *got, const uint32_t *want, size_t n)
{
   size_t bad = 0;
   if (!opt_verify) {
      printf("%s: not verified (--no-verify)\n", name);
      return 0;
   }
   for (size_t i = 0; i < n; i++)
      if (got[i] != want[i] && bad++ < 5)
         fprintf(stderr, "  %s[%zu] = 0x%08x, expected 0x%08x\n", name, i, got[i], want[i]);
   printf("%s: %s (%zu of %zu wrong)\n", name, bad ? "FAIL" : "PASS", bad, n);
   return bad != 0;
}

#define CHECK_N 65536u

static int
cmd_check(void)
{
   cl_platform_id plat;
   cl_device_id dev;
   int r = pick(&plat, &dev);
   if (r)
      return r;

   cl_int e;
   cl_context ctx = clCreateContext(NULL, 1, &dev, NULL, NULL, &e);
   CHECK(e);
   cl_command_queue q = make_queue(ctx, dev, &e);
   CHECK(e);
   cl_program p;
   if ((r = build(ctx, dev, check_src, &p)))
      return r;

   uint32_t *a = malloc(CHECK_N * 4), *got = malloc(CHECK_N * 4), *want = malloc(CHECK_N * 4);
   uint32_t seed = 42;
   int fail = 0;
   for (uint32_t i = 0; i < CHECK_N; i++)
      a[i] = rnd(&seed);
   cl_mem ba = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, CHECK_N * 4, a, &e);
   CHECK(e);

   /* ids: sizes whose rows and slabs do not divide evenly, with and
    * without an offset. += finds a work-group that ran twice. */
   static const struct {
      cl_uint dim;
      size_t g[3], l[3], o[3];
   } rng[] = {
      { 1, { 65536, 1, 1 }, { 64, 1, 1 }, { 0, 0, 0 } },
      { 1, { 40000, 1, 1 }, { 8, 1, 1 }, { 77, 0, 0 } },
      { 2, { 208, 176, 1 }, { 16, 8, 1 }, { 0, 0, 0 } },
      { 2, { 12, 300, 1 }, { 4, 3, 1 }, { 5, 9, 0 } },
      { 3, { 36, 28, 24 }, { 4, 4, 2 }, { 0, 0, 0 } },
      { 3, { 10, 21, 44 }, { 2, 3, 4 }, { 3, 1, 2 } },
   };
   cl_kernel k = clCreateKernel(p, "ids", &e);
   CHECK(e);
   for (size_t t = 0; t < sizeof rng / sizeof rng[0]; t++) {
      const size_t *g = rng[t].g, *l = rng[t].l, *o = rng[t].o;
      size_t n = g[0] * g[1] * g[2];
      cl_uint w = (cl_uint)g[0], h = (cl_uint)g[1];
      char name[32];
      memset(got, 0, n * 4);
      cl_mem bo = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, n * 4, got, &e);
      CHECK(e);
      CHECK(clSetKernelArg(k, 0, sizeof bo, &bo));
      CHECK(clSetKernelArg(k, 1, sizeof w, &w));
      CHECK(clSetKernelArg(k, 2, sizeof h, &h));
      CHECK(clEnqueueNDRangeKernel(q, k, rng[t].dim, o, g, l, 0, NULL, NULL));
      CHECK(clEnqueueReadBuffer(q, bo, CL_TRUE, 0, n * 4, got, 0, NULL, NULL));
      for (size_t z = 0; z < g[2]; z++)
         for (size_t y = 0; y < g[1]; y++)
            for (size_t x = 0; x < g[0]; x++) {
               uint32_t v = (uint32_t)((x + o[0]) + 1000 * (y + o[1]) + 1000000 * (z + o[2]));
               v = v * 31u + (uint32_t)(x / l[0] + 100 * (y / l[1]) + 10000 * (z / l[2]));
               v = v * 31u + (uint32_t)(x % l[0] + 16 * (y % l[1]) + 256 * (z % l[2]));
               v = v * 31u + (uint32_t)(g[0] / l[0] + 7 * (g[1] / l[1]) + 49 * (g[2] / l[2]));
               v = v * 31u + (uint32_t)(g[0] + 3 * g[1] + 9 * g[2]);
               want[(z * g[1] + y) * g[0] + x] = v * 31u + rng[t].dim;
            }
      snprintf(name, sizeof name, "ids %uD%s", rng[t].dim, o[0] ? " offset" : "");
      fail |= judge(name, got, want, n);
      clReleaseMemObject(bo);
   }
   clReleaseKernel(k);

   /* The one-buffer-in, one-buffer-out kernels. */
   static const char *names[] = { "arith", "farith", "scan", "hist", "bytes" };
   for (size_t t = 0; t < sizeof names / sizeof names[0]; t++) {
      size_t global = CHECK_N, local = 64, n = CHECK_N;
      memset(got, 0, CHECK_N * 4);
      memset(want, 0, CHECK_N * 4);
      cl_mem bo = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, CHECK_N * 4, got, &e);
      CHECK(e);
      k = clCreateKernel(p, names[t], &e);
      CHECK(e);
      CHECK(clSetKernelArg(k, 0, sizeof ba, &ba));
      CHECK(clSetKernelArg(k, 1, sizeof bo, &bo));
      if (t == 2)
         CHECK(clSetKernelArg(k, 2, local * 4, NULL));
      CHECK(clEnqueueNDRangeKernel(q, k, 1, NULL, &global, &local, 0, NULL, NULL));
      CHECK(clEnqueueReadBuffer(q, bo, CL_TRUE, 0, CHECK_N * 4, got, 0, NULL, NULL));
      switch (t) {
      case 0:
         for (uint32_t i = 0; i < n; i++) {
            uint32_t x = a[i], y = a[i ^ 1], s = y & 31u;
            uint32_t v = (uint32_t)(((uint64_t)x * y) >> 32) ^ (s ? x << s | x >> (32 - s) : x) ^
                         (x / (y | 1u)) ^ (x % (y | 1u));
            uint64_t l = (uint64_t)x * y + 0x123456789ull;
            v += (x >> s | (x >> 31 && s ? ~0u << (32 - s) : 0u)) + c_popcount(x) + c_clz(y);
            want[i] = v ^ ((uint32_t)(l >> 32) + (uint32_t)l);
         }
         break;
      case 1: {
         /* Not bit exact: x / y may be 2.5 ulp off, sqrt 3. */
         size_t bad = 0;
         for (uint32_t i = 0; i < n && opt_verify; i++) {
            double x = a[i] & 0xffffu, y = (a[i] >> 16) + 1.0;
            double v = x / y + sqrt(x) + (x * 0.5 + y);
            float f;
            memcpy(&f, &got[i], 4);
            if (!(fabs(f - v) <= 1e-6 * v) && bad++ < 5)
               fprintf(stderr, "  farith[%u] = %.9g, expected %.9g\n", i, f, v);
         }
         if (opt_verify)
            printf("farith: %s (%zu of %zu wrong)\n", bad ? "FAIL" : "PASS", bad, n);
         fail |= bad != 0;
         break;
      }
      case 2:
         for (uint32_t i = 0; i < n; i += 64) {
            uint32_t s = 0;
            for (uint32_t j = 0; j < 64; j++) {
               s += a[i + j];
               want[i + 63 - j] = s;
            }
         }
         break;
      case 3:
         n = 258;
         for (uint32_t i = 0; i < CHECK_N; i++) {
            want[a[i] & 255u]++;
            want[256] += a[i] & 255u;
            if (a[i] > want[257])
               want[257] = a[i];
         }
         break;
      case 4:
         n = CHECK_N / 4;
         for (uint32_t i = 0; i < CHECK_N; i++)
            ((uint8_t *)want)[i] = (uint8_t)(a[i] >> 11);
         break;
      }
      if (t != 1)
         fail |= judge(names[t], got, want, n);
      clReleaseKernel(k);
      clReleaseMemObject(bo);
   }

   clReleaseMemObject(ba);
   clReleaseProgram(p);
   clReleaseCommandQueue(q);
   clReleaseContext(ctx);
   free(a);
   free(got);
   free(want);
   printf("check: %s\n", !opt_verify ? "not verified" : fail ? "FAIL" : "PASS");
   return fail;
}

/* ---- long: one NDRange past the GPU timeout ---- */

/* A chain of steps no compiler shortens. */
static const char *long_src =
   "__kernel void steps(__global uint *o, uint n)\n"
   "{\n"
   "   uint x = get_global_id(0) * 256u + get_global_id(1);\n"
   "   for (uint i = 0; i < n; i++)\n"
   "      x = (x ^ 0x5bd1e995u) * 1664525u;\n"
   "   o[get_global_id(1) * get_global_size(0) + get_global_id(0)] = x;\n"
   "}\n";

static uint32_t
c_steps(uint32_t x, uint32_t n)
{
   for (uint32_t i = 0; i < n; i++)
      x = (x ^ 0x5bd1e995u) * 1664525u;
   return x;
}

static int
cmd_long(double ms)
{
   cl_platform_id plat;
   cl_device_id dev;
   int r = pick(&plat, &dev);
   if (r)
      return r;

   cl_int e;
   cl_context ctx = clCreateContext(NULL, 1, &dev, NULL, NULL, &e);
   CHECK(e);
   cl_command_queue q = clCreateCommandQueue(ctx, dev, 0, &e);
   CHECK(e);
   cl_program p;
   if ((r = build(ctx, dev, long_src, &p)))
      return r;
   cl_kernel k = clCreateKernel(p, "steps", &e);
   CHECK(e);

   size_t global[2] = { 1024, 256 }, local[2] = { 8, 8 }, n = global[0] * global[1];
   uint32_t *got = malloc(n * 4);
   cl_mem bo = clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, n * 4, NULL, &e);
   CHECK(e);
   CHECK(clSetKernelArg(k, 0, sizeof bo, &bo));

   /* How many steps ms takes: longer runs until one is worth timing. */
   cl_uint steps = 256;
   double took = 0;
   for (int pass = 0; pass < 12; pass++) {
      double t0 = now_ms();
      CHECK(clSetKernelArg(k, 1, sizeof steps, &steps));
      CHECK(clEnqueueNDRangeKernel(q, k, 2, NULL, global, local, 0, NULL, NULL));
      CHECK(clFinish(q));
      took = now_ms() - t0;
      if (took >= 100 || steps >= 1u << 20)
         break;
      steps *= 4;
   }
   double want = steps * ms / (took > 0.01 ? took : 0.01);
   steps = want < 1 ? 1 : want > 5e7 ? 50000000u : (cl_uint)want;
   printf("long: %u steps for about %.0f ms\n", steps, ms);

   double t0 = now_ms();
   cl_event ev;
   cl_int st = 0;
   CHECK(clSetKernelArg(k, 1, sizeof steps, &steps));
   CHECK(clEnqueueNDRangeKernel(q, k, 2, NULL, global, local, 0, NULL, &ev));
   e = clWaitForEvents(1, &ev);
   took = now_ms() - t0;
   clGetEventInfo(ev, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof st, &st, NULL);
   printf("long: %.0f ms, event status %d\n", took, (int)st);
   if (e != CL_SUCCESS || st != CL_COMPLETE) {
      fprintf(stderr, "FAIL the kernel did not complete: %d, event %d (a GPU timeout?)\n", (int)e, (int)st);
      return 2;
   }
   CHECK(clEnqueueReadBuffer(q, bo, CL_TRUE, 0, n * 4, got, 0, NULL, NULL));

   size_t bad = 0, checked = 0;
   if (opt_verify) {
      /* The CPU runs the chain too, so not for every item: the corners
       * and items spread over every part of the range, two seconds long. */
      double c0 = now_ms();
      for (size_t i = 0; i < n && (i < 16 || now_ms() - c0 < 2000); i++) {
         size_t at = i == 0 ? 0 : i == 1 ? n - 1 : (i * 40503u) % n;
         uint32_t x = (uint32_t)((at % global[0]) * 256u + at / global[0]);
         uint32_t v = c_steps(x, steps);
         checked++;
         if (got[at] != v && bad++ < 5)
            fprintf(stderr, "  o[%zu] = 0x%08x, expected 0x%08x\n", at, got[at], v);
      }
      printf("long: %s (%zu of %zu wrong)\n", bad ? "FAIL" : "PASS", bad, checked);
   } else {
      printf("long: not verified (--no-verify)\n");
   }
   clReleaseEvent(ev);
   clReleaseMemObject(bo);
   clReleaseKernel(k);
   clReleaseProgram(p);
   clReleaseCommandQueue(q);
   clReleaseContext(ctx);
   free(got);
   return bad ? 1 : 0;
}

static int
usage(void)
{
   fprintf(stderr,
           "usage: cltest [--platform S] [--device S] [--expect S] [--no-verify]\n"
           "              list | vecadd [n] | sgemm [n] [iters] | check | long [ms] | all\n");
   return 2;
}

int
main(int argc, char **argv)
{
   int i = 1;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
      if (!strcmp(argv[i], "--platform") && i + 1 < argc)
         opt_platform = argv[++i];
      else if (!strcmp(argv[i], "--device") && i + 1 < argc)
         opt_device = argv[++i];
      else if (!strcmp(argv[i], "--expect") && i + 1 < argc)
         opt_expect = argv[++i];
      else if (!strcmp(argv[i], "--no-verify"))
         opt_verify = 0;
      else
         return usage();
   }
   if (i >= argc)
      return usage();
   const char *cmd = argv[i++];
   if (!strcmp(cmd, "list"))
      return cmd_list();
   if (!strcmp(cmd, "vecadd"))
      return cmd_vecadd(i < argc ? (size_t)strtoull(argv[i], NULL, 0) : 1u << 20);
   if (!strcmp(cmd, "sgemm"))
      return cmd_sgemm(i < argc ? (size_t)strtoull(argv[i], NULL, 0) : 256,
                       i + 1 < argc ? atoi(argv[i + 1]) : 5);
   if (!strcmp(cmd, "all")) {
      int r = cmd_list();
      if (r)
         return r;
      if ((r = cmd_vecadd(1u << 20)))
         return r;
      if ((r = cmd_sgemm(256, 5)))
         return r;
      return cmd_check();
   }
   if (!strcmp(cmd, "check"))
      return cmd_check();
   if (!strcmp(cmd, "long"))
      return cmd_long(i < argc ? atof(argv[i]) : 5000);
   return usage();
}
