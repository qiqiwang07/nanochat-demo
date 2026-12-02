/* ============================================================================
 * cl_gemm.h —— 用集成显卡跑矩阵乘法（nanogpt 的可选加速后端）
 *
 * 设计要点：
 *   · 动态加载 OpenCL.dll，不依赖编译期头文件/库
 *   · 三个缓冲（A/B/C）复用到最大尺寸，避免每步重新分配
 *   · 一个内核支持四种组合：A 是否转置、B 是否转置、C 是否累加
 *   · 出错自动降级：GPU 不可用返回 0，调用方继续用 CPU 路径
 *
 * 用法（nanogpt.c）：
 *   #ifdef USE_CL
 *   #include "cl_gemm.h"
 *   #endif
 *   在 mm_nn 开头： if (cl_gemm(A,B,C,M,K,N,0,0,0)) return;
 * ==========================================================================*/
#ifndef CL_GEMM_H
#define CL_GEMM_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef int cl_int;
typedef unsigned int cl_uint;
typedef void *cl_mem;
typedef void *cl_kernel;
typedef void *cl_program;
typedef void *cl_context;
typedef void *cl_command_queue;
typedef void *cl_device_id;
typedef void *cl_platform_id;
typedef unsigned long long cl_bitfield;
typedef long long cl_context_properties;

#define CL_MEM_READ_ONLY  (1 << 2)
#define CL_MEM_WRITE_ONLY (1 << 1)
#define CL_MEM_READ_WRITE (1 << 0)
#define CL_MEM_COPY_HOST_PTR (1 << 5)
#define CL_TRUE 1
#define CL_DEVICE_TYPE_GPU 4

#define CL_NF 15
static void *clF[CL_NF];
static int cl_ok = -1;
static cl_context cl_ctx;
static cl_command_queue cl_q;
static cl_kernel cl_k;
static cl_mem cl_bA, cl_bB, cl_bC;
static size_t cl_cA, cl_cB, cl_cC;

static const char *CL_FN[CL_NF] = {
    "clGetPlatformIDs", "clGetDeviceIDs", "clCreateContext", "clCreateCommandQueue",
    "clCreateProgramWithSource", "clBuildProgram", "clGetProgramBuildInfo", "clCreateKernel",
    "clCreateBuffer", "clSetKernelArg", "clEnqueueNDRangeKernel", "clEnqueueWriteBuffer",
    "clEnqueueReadBuffer", "clFinish", "clReleaseMemObject"};

/* 内核：C[M,N] (+)= opA(A)[M,K] @ opB(B)[K,N]
 * tA=1 表示 A 以 [K][M] 存放（转置读）；tB=1 表示 B 以 [N][K] 存放 */
static const char *CL_SRC =
    "#define BM 64\n#define BN 64\n#define BK 16\n#define TM 4\n#define TN 4\n#define PAD 4\n"
    "__kernel __attribute__((reqd_work_group_size(16,16,1)))\n"
    "void gemm(__global const float *A, __global const float *B, __global float *C,\n"
    "          const int M, const int N, const int K, const int tA, const int tB, const int accum) {\n"
    "    __local float As[BK][BM + PAD];\n"
    "    __local float Bs[BK][BN + PAD];\n"
    "    const int lx = get_local_id(0), ly = get_local_id(1);\n"
    "    const int gx = get_group_id(0) * BN, gy = get_group_id(1) * BM;\n"
    "    float acc[TM][TN];\n"
    "    for (int i = 0; i < TM; i++) for (int j = 0; j < TN; j++) acc[i][j] = 0.0f;\n"
    "    int nk = (K + BK - 1) / BK;\n"
    "    for (int kb = 0; kb < nk; kb++) {\n"
    "        int k0 = kb * BK;\n"
    "        for (int t = 0; t < (BM * BK) / 256; t++) {\n"
    "            int idx = t * 256 + ly * 16 + lx, r = idx / BK, c = idx % BK;\n"
    "            int gr = gy + r, gk = k0 + c;\n"
    "            float v = 0.0f;\n"
    "            if (gr < M && gk < K) v = tA ? A[(size_t)gk * M + gr] : A[(size_t)gr * K + gk];\n"
    "            As[c][r] = v;\n"
    "        }\n"
    "        for (int t = 0; t < (BN * BK) / 256; t++) {\n"
    "            int idx = t * 256 + ly * 16 + lx, r = idx / BN, c = idx % BN;\n"
    "            int gk = k0 + r, gc = gx + c;\n"
    "            float v = 0.0f;\n"
    "            if (gk < K && gc < N) v = tB ? B[(size_t)gc * K + gk] : B[(size_t)gk * N + gc];\n"
    "            Bs[r][c] = v;\n"
    "        }\n"
    "        barrier(CLK_LOCAL_MEM_FENCE);\n"
    "        for (int k = 0; k < BK; k++) {\n"
    "            float a[TM], b[TN];\n"
    "            for (int i = 0; i < TM; i++) a[i] = As[k][ly * TM + i];\n"
    "            for (int j = 0; j < TN; j++) b[j] = Bs[k][lx * TN + j];\n"
    "            for (int i = 0; i < TM; i++) for (int j = 0; j < TN; j++) acc[i][j] += a[i] * b[j];\n"
    "        }\n"
    "        barrier(CLK_LOCAL_MEM_FENCE);\n"
    "    }\n"
    "    for (int i = 0; i < TM; i++) for (int j = 0; j < TN; j++) {\n"
    "        int r = gy + ly * TM + i, c = gx + lx * TN + j;\n"
    "        if (r < M && c < N) {\n"
    "            if (accum) C[(size_t)r * N + c] += acc[i][j];\n"
    "            else       C[(size_t)r * N + c] = acc[i][j];\n"
    "        }\n"
    "    }\n"
    "}\n";

static int cl_init(void) {
    if (cl_ok >= 0) return cl_ok;
    cl_ok = 0;
    HMODULE h = LoadLibraryA("OpenCL.dll");
    if (!h) return 0;
    for (int i = 0; i < CL_NF; i++) {
        clF[i] = (void *)GetProcAddress(h, CL_FN[i]);
        if (!clF[i]) return 0;
    }
    cl_platform_id plat[4];
    cl_uint np = 0;
    ((cl_int (*)(cl_uint, cl_platform_id *, cl_uint *))clF[0])(4, plat, &np);
    if (!np) return 0;
    cl_device_id dev[4];
    cl_uint nd = 0;
    ((cl_int (*)(cl_platform_id, cl_bitfield, cl_uint, cl_device_id *, cl_uint *))clF[1])
        (plat[0], CL_DEVICE_TYPE_GPU, 4, dev, &nd);
    if (!nd) return 0;
    cl_int err = 0;
    cl_ctx = ((cl_context (*)(const cl_context_properties *, cl_uint, const cl_device_id *,
                              void *, void *, cl_int *))clF[2])(NULL, 1, dev, NULL, NULL, &err);
    if (!cl_ctx) return 0;
    cl_q = ((cl_command_queue (*)(cl_context, cl_device_id, cl_bitfield, cl_int *))clF[3])
        (cl_ctx, dev[0], 0, &err);
    if (!cl_q || err != 0) return 0;
    cl_program prog =
        ((cl_program (*)(cl_context, cl_uint, const char **, const size_t *, cl_int *))clF[4])
            (cl_ctx, 1, &CL_SRC, NULL, &err);
    if (!prog || err != 0) return 0;
    if (((cl_int (*)(cl_program, cl_uint, const cl_device_id *, const char *, void *, void *))clF[5])
            (prog, 1, dev, "-cl-fast-relaxed-math -cl-mad-enable", NULL, NULL) != 0)
        return 0;
    cl_k = ((cl_kernel (*)(cl_program, const char *, cl_int *))clF[7])(prog, "gemm", &err);
    if (!cl_k) return 0;
    cl_ok = 1;
    fprintf(stderr, "[cl] 集成显卡加速已启用\n");
    return 1;
}

static int cl_ready(void) { return cl_init(); }

static cl_mem cl_buf(cl_mem *buf, size_t *cap, size_t need) {
    cl_int err = 0;
    if (*buf && *cap >= need) return *buf;
    cl_mem next = ((cl_mem (*)(cl_context, cl_bitfield, size_t, void *, cl_int *))clF[8])
        (cl_ctx, CL_MEM_READ_WRITE, need, NULL, &err);
    if (!next || err != 0) return NULL;
    if (*buf && ((cl_int (*)(cl_mem))clF[14])(*buf) != 0) {
        ((cl_int (*)(cl_mem))clF[14])(next);
        return NULL;
    }
    *buf = next;
    *cap = need;
    return *buf;
}

/* 返回 1 成功；0 表示不可用或失败（调用方必须回退 CPU） */
static int cl_gemm(const float *A, const float *B, float *C, int M, int K, int N,
                   int tA, int tB, int accum) {
    if (!cl_init()) return 0;
    size_t szA = (size_t)M * K * sizeof(float);
    size_t szB = (size_t)K * N * sizeof(float);
    size_t szC = (size_t)M * N * sizeof(float);
    cl_mem dA = cl_buf(&cl_bA, &cl_cA, szA);
    cl_mem dB = cl_buf(&cl_bB, &cl_cB, szB);
    cl_mem dC = cl_buf(&cl_bC, &cl_cC, szC);
    if (!dA || !dB || !dC) return 0;

    if (((cl_int (*)(cl_command_queue, cl_mem, cl_int, size_t, size_t, const void *, cl_uint,
                 const void *, void *))clF[11])(cl_q, dA, CL_TRUE, 0, szA, A, 0, NULL, NULL) != 0)
        return 0;
    if (((cl_int (*)(cl_command_queue, cl_mem, cl_int, size_t, size_t, const void *, cl_uint,
                 const void *, void *))clF[11])(cl_q, dB, CL_TRUE, 0, szB, B, 0, NULL, NULL) != 0)
        return 0;
    if (accum)                                   /* 累加模式：C 的旧值也要传上去 */
        if (((cl_int (*)(cl_command_queue, cl_mem, cl_int, size_t, size_t, const void *, cl_uint,
                     const void *, void *))clF[11])(cl_q, dC, CL_TRUE, 0, szC, C, 0, NULL, NULL) != 0)
            return 0;

    cl_int (*set_arg)(cl_kernel, cl_uint, size_t, const void *) =
        (cl_int (*)(cl_kernel, cl_uint, size_t, const void *))clF[9];
    if (set_arg(cl_k, 0, sizeof(cl_mem), &dA) ||
        set_arg(cl_k, 1, sizeof(cl_mem), &dB) ||
        set_arg(cl_k, 2, sizeof(cl_mem), &dC) ||
        set_arg(cl_k, 3, sizeof(int), &M) ||
        set_arg(cl_k, 4, sizeof(int), &N) ||
        set_arg(cl_k, 5, sizeof(int), &K) ||
        set_arg(cl_k, 6, sizeof(int), &tA) ||
        set_arg(cl_k, 7, sizeof(int), &tB) ||
        set_arg(cl_k, 8, sizeof(int), &accum)) return 0;

    size_t gsz[2] = {(size_t)((N + 63) / 64) * 16, (size_t)((M + 63) / 64) * 16};
    size_t lsz[2] = {16, 16};
    cl_int e2 = ((cl_int (*)(cl_command_queue, cl_kernel, cl_uint, const size_t *,
                             const size_t *, const size_t *, cl_uint, const void *, void *))clF[10])
        (cl_q, cl_k, 2, NULL, gsz, lsz, 0, NULL, NULL);
    if (e2 != 0) return 0;
    if (((cl_int (*)(cl_command_queue))clF[13])(cl_q) != 0) return 0;
    if (((cl_int (*)(cl_command_queue, cl_mem, cl_int, size_t, size_t, void *, cl_uint,
                 const void *, void *))clF[12])(cl_q, dC, CL_TRUE, 0, szC, C, 0, NULL, NULL) != 0)
        return 0;
    return 1;
}

#endif /* CL_GEMM_H */
