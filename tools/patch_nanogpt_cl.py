# -*- coding: utf-8 -*-
"""把三个矩阵乘法接到集成显卡上（用 -DUSE_CL 开关控制）。

映射关系：
    mm_nn(A[M,K], B[K,N])  → C[M,N] += A @ B          → cl_gemm(tA=0, tB=0)
    mm_nt(A[M,K], B[N,K])  → C[M,N] += A @ B^T        → cl_gemm(tA=0, tB=1)
    mm_tn(A[M,K], B[M,N])  → C[K,N] += A^T @ B        → cl_gemm(M'=K, K'=M, N'=N, tA=1)

三者都是累加语义，所以 accum=1。
"""
import ast
import io

P = r'C:\Users\Lenovo\ai\nanochat-demo\src\nanogpt.c'
t = io.open(P, encoding='utf-8').read()
changed = []

# ---------- 1) 引入头文件 ----------
if 'cl_gemm.h' not in t:
    anchor = '#include <windows.h>'
    if anchor in t:
        t = t.replace(anchor, anchor + '\n#ifdef USE_CL\n#include "cl_gemm.h"   /* 集成显卡矩阵乘法后端 */\n#endif', 1)
        changed.append('include')
    else:
        # 没有 windows.h 就插在第一个 #include 之后
        i = t.find('#include')
        j = t.find('\n', i) + 1
        t = t[:j] + '#ifdef USE_CL\n#include "cl_gemm.h"\n#endif\n' + t[j:]
        changed.append('include(alt)')

# ---------- 2) 三个函数各加一句 GPU 快速路径 ----------
def add_fast_path(func_sig, call_line):
    global t
    i = t.find(func_sig)
    if i < 0:
        print('未找到', func_sig)
        return False
    brace = t.find('{', i)
    insert = '\n#ifdef USE_CL\n    ' + call_line + '   /* 显卡可用就直接算完返回 */\n#endif'
    t = t[:brace + 1] + insert + t[brace + 1:]
    return True

ok = 0
if add_fast_path('static void mm_nn(const float *A, const float *Bm, float *C, int M, int K, int N) {',
                 'if (cl_gemm(A, Bm, C, M, K, N, 0, 0, 1)) return;'):
    ok += 1
    changed.append('mm_nn')
if add_fast_path('static void mm_nt(const float *A, const float *Bm, float *C, int M, int K, int N) {',
                 'if (cl_gemm(A, Bm, C, M, K, N, 0, 1, 1)) return;'):
    ok += 1
    changed.append('mm_nt')
if add_fast_path('static void mm_tn(const float *A, const float *Bm, float *C, int M, int K, int N) {',
                 'if (cl_gemm(A, Bm, C, K, M, N, 1, 0, 1)) return;'):
    ok += 1
    changed.append('mm_tn')

# C 文件不做 Python 语法检查，交给编译器验证
io.open(P, 'w', encoding='utf-8', newline='\n').write(t)
print('已改动：' + '、'.join(changed))
