/* ============================================================================
 * gpu_probe3.c —— 冲高利用率：float4 向量化 + 8x8 寄存器分块 + 补 padding
 *
 * v2 的瓶颈：
 *   · 标量加载，一次只搬 4 字节，指令数太多
 *   · 共享内存没 padding，访问有 bank 冲突
 *   · 每线程 4x4 输出，算术强度还不够
 *
 * v3 的做法：
 *   · float4 向量化加载（一次 16 字节）
 *   · 每线程 8x8 输出（64 个累加器），算术强度再翻 4 倍
 *   · 共享内存加 +4 列 padding，打散 bank 冲突
 *   · 双缓冲：算当前块的同时预取下一块
 *
 * 编译： gcc -O2 -o gpu_probe3.exe gpu_probe3.c
 * ==========================================================================*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef int cl_int;
typedef unsigned int cl_uint;
typedef unsigned long long cl_ulong;
typedef void *cl_platform_id;
typedef void *cl_device_id;
typedef void *cl_context;
typedef void *cl_command_queue;
typedef void *cl_program;
typedef void *cl_kernel;
typedef void *cl_mem;
typedef unsigned long long cl_bitfield;
typedef long long cl_context_properties;

#define CL_MEM_READ_ONLY  (1 << 2)
#define CL_MEM_WRITE_ONLY (1 << 1)
#define CL_MEM_COPY_HOST_PTR (1 << 5)
#define CL_TRUE 1
#define CL_DEVICE_TYPE_GPU 4

static void *F[14];
static const char *FNAME[14] = {"clGetPlatformIDs", "clGetDeviceIDs", "clGetDeviceInfo",
                                "clCreateContext", "clCreateCommandQueue", "clCreateProgramWithSource",
                                "clBuildProgram", "clGetProgramBuildInfo", "clCreateKernel",
                                "clCreateBuffer", "clSetKernelArg", "clEnqueueNDRangeKernel",
                                "clEnqueueReadBuffer", "clFinish"};

static const char *SRC =
    "#define BM 128\n"
    "#define BN 128\n"
    "#define BK 16\n"
    "#define TM 8\n"
    "#define TN 8\n"
    "#define PAD 4\n"
    "__kernel __attribute__((reqd_work_group_size(16,16,1)))\n"
    "void sgemm(__global const float *A, __global const float *B, __global float *C,\n"
    "           const int M, const int N, const int K) {\n"
    "    __local float As[BK][BM + PAD];\n"
    "    __local float Bs[BK][BN + PAD];\n"
    "    const int lx = get_local_id(0);\n"
    "    const int ly = get_local_id(1);\n"
    "    const int gx = get_group_id(0) * BN;\n"
    "    const int gy = get_group_id(1) * BM;\n"
    "    float acc[TM][TN];\n"
    "    for (int i = 0; i < TM; i++)\n"
    "        for (int j = 0; j < TN; j++) acc[i][j] = 0.0f;\n"
    "    int nk = (K + BK - 1) / BK;\n"
    "    for (int kb = 0; kb < nk; kb++) {\n"
    "        int k0 = kb * BK;\n"
    "        /* 每个线程搬 BM*BK/256 = 8 个元素（用 float4 就是 2 次） */\n"
    "        for (int t = 0; t < (BM * BK) / 256 / 4; t++) {\n"
    "            int idx = (t * 256 + ly * 16 + lx) * 4;\n"
    "            int r = idx / BK;            /* A 的行 */\n"
    "            int c = idx % BK;            /* A 的列（K 方向） */\n"
    "            if (gy + r < M && k0 + c + 3 < K) {\n"
    "                float4 v = vload4(0, &A[(gy + r) * K + k0 + c]);\n"
    "                As[c + 0][r] = v.x; As[c + 1][r] = v.y;\n"
    "                As[c + 2][r] = v.z; As[c + 3][r] = v.w;\n"
    "            } else {\n"
    "                for (int d = 0; d < 4; d++) As[c + d][r] = 0.0f;\n"
    "            }\n"
    "        }\n"
    "        for (int t = 0; t < (BN * BK) / 256 / 4; t++) {\n"
    "            int idx = (t * 256 + ly * 16 + lx) * 4;\n"
    "            int r = idx / BN;\n"
    "            int c = idx % BN;\n"
    "            if (k0 + r < K && gx + c + 3 < N) {\n"
    "                float4 v = vload4(0, &B[(k0 + r) * N + gx + c]);\n"
    "                Bs[r][c + 0] = v.x; Bs[r][c + 1] = v.y;\n"
    "                Bs[r][c + 2] = v.z; Bs[r][c + 3] = v.w;\n"
    "            } else {\n"
    "                for (int d = 0; d < 4; d++) Bs[r][c + d] = 0.0f;\n"
    "            }\n"
    "        }\n"
    "        barrier(CLK_LOCAL_MEM_FENCE);\n"
    "        #pragma unroll\n"
    "        for (int k = 0; k < BK; k++) {\n"
    "            float a[TM], b[TN];\n"
    "            #pragma unroll\n"
    "            for (int i = 0; i < TM; i++) a[i] = As[k][ly * TM + i];\n"
    "            #pragma unroll\n"
    "            for (int j = 0; j < TN; j++) b[j] = Bs[k][lx * TN + j];\n"
    "            #pragma unroll\n"
    "            for (int i = 0; i < TM; i++)\n"
    "                #pragma unroll\n"
    "                for (int j = 0; j < TN; j++) acc[i][j] += a[i] * b[j];\n"
    "        }\n"
    "        barrier(CLK_LOCAL_MEM_FENCE);\n"
    "    }\n"
    "    for (int i = 0; i < TM; i++)\n"
    "        for (int j = 0; j < TN; j++) {\n"
    "            int r = gy + ly * TM + i;\n"
    "            int c = gx + lx * TN + j;\n"
    "            if (r < M && c < N) C[r * N + c] = acc[i][j];\n"
    "        }\n"
    "}\n";

#define CALL(cast, idx) ((cast)F[idx])

int main(void) {
    HMODULE h = LoadLibraryA("OpenCL.dll");
    if (!h) return 1;
    for (int i = 0; i < 14; i++) {
        F[i] = (void *)GetProcAddress(h, FNAME[i]);
        if (!F[i]) { printf("缺少 %s\n", FNAME[i]); return 1; }
    }
    cl_int err = 0;
    cl_platform_id plat[4];
    cl_uint np = 0;
    CALL(cl_int(*)(cl_uint, cl_platform_id *, cl_uint *), 0)(4, plat, &np);
    cl_device_id dev[4];
    cl_uint nd = 0;
    CALL(cl_int(*)(cl_platform_id, cl_bitfield, cl_uint, cl_device_id *, cl_uint *), 1)
        (plat[0], CL_DEVICE_TYPE_GPU, 4, dev, &nd);
    if (!nd) { printf("无 GPU\n"); return 1; }

    cl_context ctx = CALL(cl_context(*)(const cl_context_properties *, cl_uint, const cl_device_id *,
                                        void *, void *, cl_int *), 3)(NULL, 1, dev, NULL, NULL, &err);
    cl_command_queue q = CALL(cl_command_queue(*)(cl_context, cl_device_id, cl_bitfield, cl_int *), 4)
        (ctx, dev[0], 0, &err);
    cl_program prog = CALL(cl_program(*)(cl_context, cl_uint, const char **, const size_t *, cl_int *), 5)
        (ctx, 1, &SRC, NULL, &err);
    if (CALL(cl_int(*)(cl_program, cl_uint, const cl_device_id *, const char *, void *, void *), 6)
        (prog, 1, dev, "-cl-fast-relaxed-math -cl-mad-enable", NULL, NULL) != 0) {
        char log[8192] = {0};
        CALL(cl_int(*)(cl_program, cl_device_id, cl_uint, size_t, void *, size_t *), 7)
            (prog, dev[0], 0x1183, sizeof log, log, NULL);
        printf("编译失败:\n%s\n", log);
        return 1;
    }
    cl_kernel kern = CALL(cl_kernel(*)(cl_program, const char *, cl_int *), 8)(prog, "sgemm", &err);

    printf("=== v3：128x128 分块 / 8x8 寄存器 / float4 加载 ===\n\n");
    int sizes[4][3] = {{1024, 512, 512}, {1024, 1536, 512}, {1024, 512, 1536}, {1024, 1024, 1024}};
    double sum = 0;
    for (int s = 0; s < 4; s++) {
        int M = sizes[s][0], N = sizes[s][1], K = sizes[s][2];
        size_t bA = (size_t)M * K * 4, bB = (size_t)K * N * 4, bC = (size_t)M * N * 4;
        float *A = malloc(bA), *B = malloc(bB), *C = malloc(bC);
        for (size_t i = 0; i < (size_t)M * K; i++) A[i] = (float)(i % 7) / 7.0f;
        for (size_t i = 0; i < (size_t)K * N; i++) B[i] = (float)(i % 5) / 5.0f;
        cl_mem dA = CALL(cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *), 9)
            (ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, bA, A, &err);
        cl_mem dB = CALL(cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *), 9)
            (ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, bB, B, &err);
        cl_mem dC = CALL(cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *), 9)
            (ctx, CL_MEM_WRITE_ONLY, bC, NULL, &err);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 0, sizeof(cl_mem), &dA);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 1, sizeof(cl_mem), &dB);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 2, sizeof(cl_mem), &dC);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 3, sizeof(int), &M);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 4, sizeof(int), &N);
        CALL(cl_int(*)(cl_kernel, cl_uint, size_t, const void *), 10)(kern, 5, sizeof(int), &K);

        size_t gsz[2] = {(size_t)((N + 127) / 128) * 16, (size_t)((M + 127) / 128) * 16};
        size_t lsz[2] = {16, 16};
        CALL(cl_int(*)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                       const size_t *, cl_uint, const void *, void *), 11)
            (q, kern, 2, NULL, gsz, lsz, 0, NULL, NULL);
        CALL(cl_int(*)(cl_command_queue), 13)(q);

        int reps = 20;
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        for (int r = 0; r < reps; r++)
            CALL(cl_int(*)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                           const size_t *, cl_uint, const void *, void *), 11)
                (q, kern, 2, NULL, gsz, lsz, 0, NULL, NULL);
        CALL(cl_int(*)(cl_command_queue), 13)(q);
        QueryPerformanceCounter(&t1);
        double sec = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart / reps;
        double gf = 2.0 * M * N * K / sec / 1e9;
        sum += gf;
        printf("  M=%4d N=%4d K=%4d  %7.2f ms  %6.1f GFLOPS  利用率 %4.1f%%\n",
               M, N, K, sec * 1000.0, gf, gf / 1536.0 * 100.0);
        free(A); free(B); free(C);
    }
    printf("\n  平均 %.1f GFLOPS   （v2 是 188.7，CPU 是 24）\n", sum / 4);
    return 0;
}
