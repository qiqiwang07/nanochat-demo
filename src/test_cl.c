/* ============================================================================
 * test_cl.c —— 验证 GPU 矩阵乘法的正确性与速度
 *
 * 三件事：
 *   1. 与 CPU 参考实现对比（最大误差必须 < 1e-3）
 *   2. 测三种用法（正常/转置 B/累加），对应 nanogpt 里的 mm_nn / mm_nt / mm_tn
 *   3. 报速度
 * 编译： gcc -O2 -o test_cl.exe test_cl.c
 * ==========================================================================*/
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <windows.h>

#include "cl_gemm.h"

static float rnd(void) { return (float)(rand() % 1000) / 1000.0f - 0.5f; }

/* CPU 参考：C[M,N] = A[M,K] @ B[K,N] */
static void cpu_nn(const float *A, const float *B, float *C, int M, int K, int N) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            double s = 0;
            for (int k = 0; k < K; k++) s += (double)A[(size_t)i * K + k] * B[(size_t)k * N + j];
            C[(size_t)i * N + j] = (float)s;
        }
}

/* CPU 参考：C[M,N] = A[M,K] @ B[N,K]^T （nanogpt 的 mm_nt，B 存成 [N][K]） */
static void cpu_nt(const float *A, const float *B, float *C, int M, int K, int N) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            double s = 0;
            for (int k = 0; k < K; k++) s += (double)A[(size_t)i * K + k] * B[(size_t)j * K + k];
            C[(size_t)i * N + j] = (float)s;
        }
}

int main(void) {
    if (!cl_ready()) { printf("GPU 不可用\n"); return 1; }
    int M = 128, K = 96, N = 112;          /* 故意用非 64 倍数的尺寸，检验边界 */
    size_t szA = (size_t)M * K, szB = (size_t)K * N, szC = (size_t)M * N;
    float *A = malloc(szA * 4), *B = malloc(szB * 4), *C = malloc(szC * 4), *R = malloc(szC * 4);
    srand(1);
    for (size_t i = 0; i < szA; i++) A[i] = rnd();
    for (size_t i = 0; i < szB; i++) B[i] = rnd();

    /* --- 1) 正常乘 --- */
    cpu_nn(A, B, R, M, K, N);
    if (!cl_gemm(A, B, C, M, K, N, 0, 0, 0)) { printf("GPU 调用失败\n"); return 1; }
    double e1 = 0;
    for (size_t i = 0; i < szC; i++) e1 = fmax(e1, fabs(C[i] - R[i]));
    printf("正常乘  M=%d K=%d N=%d  最大误差 %.6f  %s\n", M, K, N, e1, e1 < 1e-3 ? "PASS" : "FAIL");

    /* --- 2) B 转置（对应 mm_nt）--- */
    float *Bt = malloc(szB * 4);
    for (int k = 0; k < K; k++)
        for (int n = 0; n < N; n++) Bt[(size_t)n * K + k] = B[(size_t)k * N + n];
    cpu_nt(A, Bt, R, M, K, N);
    if (!cl_gemm(A, Bt, C, M, K, N, 0, 1, 0)) { printf("转置调用失败\n"); return 1; }
    double e2 = 0;
    for (size_t i = 0; i < szC; i++) e2 = fmax(e2, fabs(C[i] - R[i]));
    printf("B 转置  M=%d K=%d N=%d  最大误差 %.6f  %s\n", M, K, N, e2, e2 < 1e-3 ? "PASS" : "FAIL");

    /* --- 3) 累加模式 --- */
    for (size_t i = 0; i < szC; i++) C[i] = 1.0f;
    cl_gemm(A, B, C, M, K, N, 0, 0, 1);
    cpu_nn(A, B, R, M, K, N);
    double e3 = 0;
    for (size_t i = 0; i < szC; i++) e3 = fmax(e3, fabs(C[i] - (R[i] + 1.0f)));
    printf("累加模  M=%d K=%d N=%d  最大误差 %.6f  %s\n", M, K, N, e3, e3 < 1e-3 ? "PASS" : "FAIL");

    /* --- 4) 速度：训练里的真实尺寸 --- */
    int m2 = 1024, k2 = 512, n2 = 1536;
    float *A2 = malloc((size_t)m2 * k2 * 4), *B2 = malloc((size_t)k2 * n2 * 4);
    float *C2 = malloc((size_t)m2 * n2 * 4);
    for (size_t i = 0; i < (size_t)m2 * k2; i++) A2[i] = rnd();
    for (size_t i = 0; i < (size_t)k2 * n2; i++) B2[i] = rnd();
    cl_gemm(A2, B2, C2, m2, k2, n2, 0, 0, 0);      /* 预热 */
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    int reps = 10;
    QueryPerformanceCounter(&t0);
    for (int r = 0; r < reps; r++) cl_gemm(A2, B2, C2, m2, k2, n2, 0, 0, 0);
    QueryPerformanceCounter(&t1);
    double sec = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart / reps;
    printf("\n带传输开销：M=%d K=%d N=%d  %.2f ms/次  %.1f GFLOPS\n",
           m2, k2, n2, sec * 1000.0, 2.0 * m2 * k2 * n2 / sec / 1e9);
    return 0;
}
