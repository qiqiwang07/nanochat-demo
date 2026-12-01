# -*- coding: utf-8 -*-
"""修屏蔽终止条件：中文语料用全角问号，只认半角会导致屏蔽到文件末尾。"""
import io

P = r'C:\Users\Lenovo\ai\nanochat-demo\src\nanogpt.c'
t = io.open(P, encoding='utf-8').read()

if '0xFF1F' in t:
    print('已修过')
else:
    old = "                    if (cp == '?') { in_q = 0; extra = 1; }"
    new = ("                    if (cp == '?' || cp == 0xFF1F) { in_q = 0; extra = 1; }"
           "  /* 半角?和全角？都算结束，否则中文语料会一直屏蔽到结尾 */")
    assert old in t, '未匹配到终止条件'
    t = t.replace(old, new, 1)
    io.open(P, 'w', encoding='utf-8', newline='\n').write(t)
    print('已修：全角问号')
