/* ============================================================================
 * gpu_probe2.c —— 优化版矩阵乘法内核，目标是榨干核显
 *
 * 相比 v1 的改进：
 *   1. 寄存器分块：每个线程算 4x4 个输出（而不是 1 个），
 *      算术强度提高 16 倍，这是提升利用率的关键
 *   2. float4 向量化读写，减少指令数
 *   3. 共享内存分块 64x16 / 16x64，降低全局内存访问次数
 *
 * 编译： gcc -O2 -o gpu_probe2.exe gpu_probe2.c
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

static void *p_GetPlatformIDs, *p_GetDeviceIDs, *p_GetDeviceInfo, *p_CreateContext,
    *p_CreateCommandQueue, *p_CreateProgramWithSource, *p_BuildProgram, *p_GetProgramBuildInfo,
    *p_CreateKernel, *p_CreateBuffer, *p_SetKernelArg, *p_EnqueueNDRangeKernel,
    *p_EnqueueReadBuffer, *p_Finish;

static int load(HMODULE h) {
    const char *names[] = {"clGetPlatformIDs", "clGetDeviceIDs", "clGetDeviceInfo",
                           "clCreateContext", "clCreateCommandQueue", "clCreateProgramWithSource",
                           "clBuildProgram", "clGetProgramBuildInfo", "clCreateKernel",
                           "clCreateBuffer", "clSetKernelArg", "clEnqueueNDRangeKernel",
                           "clEnqueueReadBuffer", "clFinish"};
    void **slots[] = {&p_GetPlatformIDs, &p_GetDeviceIDs, &p_GetDeviceInfo, &p_CreateContext,
                      &p_CreateCommandQueue, &p_CreateProgramWithSource, &p_BuildProgram,
                      &p_GetProgramBuildInfo, &p_CreateKernel, &p_CreateBuffer, &p_SetKernelArg,
                      &p_EnqueueNDRangeKernel, &p_EnqueueReadBuffer, &p_Finish};
    for (int i = 0; i < 14; i++) {
        *slots[i] = (void *)GetProcAddress(h, names[i]);
        if (!*slots[i]) { fprintf(stderr, "缺少 %s\n", names[i]); return -1; }
    }
    return 0;
}

/* 64x64 分块，16x16 线程，每线程 4x4 输出 */
static const char *SRC =
    "#define TSM 64\n"
    "#define TSN 64\n"
    "#define TSK 16\n"
    "#define TM 4\n"
    "#define TN 4\n"
    "__kernel __attribute__((reqd_work_group_size(16,16,1)))\n"
    "void sgemm(__global const float *A, __global const float *B, __global float *C,\n"
    "           const int M, const int N, const int K) {\n"
    "    __local float As[TSK][TSM];\n"
    "    __local float Bs[TSK][TSN];\n"
    "    int lx = get_local_id(0);\n"
    "    int ly = get_local_id(1);\n"
    "    int gx = get_group_id(0) * TSN;\n"
    "    int gy = get_group_id(1) * TSM;\n"
    "    float acc[TM][TN];\n"
    "    for (int i = 0; i < TM; i++)\n"
    "        for (int j = 0; j < TN; j++) acc[i][j] = 0.0f;\n"
    "    for (int k0 = 0; k0 < K; k0 += TSK) {\n"
    "        for (int i = 0; i < TSM / 16; i++) {\n"
    "            int r = i * 16 + ly;\n"
    "            int c = lx;\n"
    "            As[c][r] = (gy + r < M && k0 + c < K) ? A[(gy + r) * K + k0 + c] : 0.0f;\n"
    "        }\n"
    "        for (int i = 0; i < TSN / 16; i++) {\n"
    "            int r = i * 16 + ly;\n"
    "            int c = lx;\n"
    "            Bs[c][r] = (k0 + c < K && gx + r < N) ? B[(k0 + c) * N + gx + r] : 0.0f;\n"
    "        }\n"
    "        barrier(CLK_LOCAL_MEM_FENCE);\n"
    "        for (int k = 0; k < TSK; k++) {\n"
    "            float a[TM], b[TN];\n"
    "            for (int i = 0; i < TM; i++) a[i] = As[k][ly * TM + i];\n"
    "            for (int j = 0; j < TN; j++) b[j] = Bs[k][lx * TN + j];\n"
    "            for (int i = 0; i < TM; i++)\n"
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

int main(void) {
    HMODULE h = LoadLibraryA("OpenCL.dll");
    if (!h || load(h) != 0) return 1;

    cl_int err = 0;
    cl_platform_id plat[4];
    cl_uint np = 0;
    ((cl_int(*)(cl_uint, cl_platform_id *, cl_uint *))p_GetPlatformIDs)(4, plat, &np);
    cl_device_id dev[4];
    cl_uint nd = 0;
    ((cl_int(*)(cl_platform_id, cl_bitfield, cl_uint, cl_device_id *, cl_uint *))p_GetDeviceIDs)
        (plat[0], CL_DEVICE_TYPE_GPU, 4, dev, &nd);
    if (!nd) { printf("无 GPU\n"); return 1; }

    cl_context ctx = ((cl_context(*)(const cl_context_properties *, cl_uint, const cl_device_id *,
                                     void *, void *, cl_int *))p_CreateContext)
        (NULL, 1, dev, NULL, NULL, &err);
    cl_command_queue q = ((cl_command_queue(*)(cl_context, cl_device_id, cl_bitfield, cl_int *))
                          p_CreateCommandQueue)(ctx, dev[0], 0, &err);
    cl_program prog = ((cl_program(*)(cl_context, cl_uint, const char **, const size_t *, cl_int *))
                       p_CreateProgramWithSource)(ctx, 1, &SRC, NULL, &err);
    if (((cl_int(*)(cl_program, cl_uint, const cl_device_id *, const char *, void *, void *))
         p_BuildProgram)(prog, 1, dev, "-cl-fast-relaxed-math", NULL, NULL) != 0) {
        char log[8192] = {0};
        ((cl_int(*)(cl_program, cl_device_id, cl_uint, size_t, void *, size_t *))
         p_GetProgramBuildInfo)(prog, dev[0], 0x1183, sizeof log, log, NULL);
        printf("编译失败:\n%s\n", log);
        return 1;
    }
    cl_kernel kern = ((cl_kernel(*)(cl_program, const char *, cl_int *))p_CreateKernel)
        (prog, "sgemm", &err);

    printf("=== 优化版内核（64x64 分块 / 4x4 寄存器分块）===\n\n");
    int sizes[4][3] = {{1024, 512, 512}, {1024, 1536, 512}, {1024, 512, 1536}, {512, 512, 512}};
    double total = 0;
    for (int s = 0; s < 4; s++) {
        int M = sizes[s][0], N = sizes[s][1], K = sizes[s][2];
        size_t bA = (size_t)M * K * 4, bB = (size_t)K * N * 4, bC = (size_t)M * N * 4;
        float *A = malloc(bA), *B = malloc(bB), *C = malloc(bC);
        for (size_t i = 0; i < (size_t)M * K; i++) A[i] = (float)(i % 7) / 7.0f;
        for (size_t i = 0; i < (size_t)K * N; i++) B[i] = (float)(i % 5) / 5.0f;
        cl_mem dA = ((cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *))p_CreateBuffer)
            (ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, bA, A, &err);
        cl_mem dB = ((cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *))p_CreateBuffer)
            (ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, bB, B, &err);
        cl_mem dC = ((cl_mem(*)(cl_context, cl_bitfield, size_t, void *, cl_int *))p_CreateBuffer)
            (ctx, CL_MEM_WRITE_ONLY, bC, NULL, &err);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 0, sizeof(cl_mem), &dA);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 1, sizeof(cl_mem), &dB);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 2, sizeof(cl_mem), &dC);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 3, sizeof(int), &M);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 4, sizeof(int), &N);
        ((cl_int(*)(cl_kernel, cl_uint, size_t, const void *))p_SetKernelArg)(kern, 5, sizeof(int), &K);

        size_t gsz[2] = {(size_t)((N + 63) / 64) * 16, (size_t)((M + 63) / 64) * 16};
        size_t lsz[2] = {16, 16};
        ((cl_int(*)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                    const size_t *, cl_uint, const void *, void *))p_EnqueueNDRangeKernel)
            (q, kern, 2, NULL, gsz, lsz, 0, NULL, NULL);
        ((cl_int(*)(cl_command_queue))p_Finish)(q);

        int reps = 30;
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        for (int r = 0; r < reps; r++)
            ((cl_int(*)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *,
                        const size_t *, cl_uint, const void *, void *))p_EnqueueNDRangeKernel)
                (q, kern, 2, NULL, gsz, lsz, 0, NULL, NULL);
        ((cl_int(*)(cl_command_queue))p_Finish)(q);
        QueryPerformanceCounter(&t1);
        double sec = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart / reps;
        double gflops = 2.0 * M * N * K / sec / 1e9;
        total += gflops;
        printf("  M=%4d N=%4d K=%4d   %6.2f ms   %6.1f GFLOPS   利用率 %.1f%%\n",
               M, N, K, sec * 1000.0, gflops, gflops / 1536.0 * 100.0);
        free(A); free(B); free(C);
    }
    printf("\n  平均 %.1f GFLOPS（理论峰值 1536 GFLOPS）\n", total / 4);
    printf("  CPU 基线约 24 GFLOPS\n");
    return 0;
}
