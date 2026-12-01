# 修改后的文件内容：
import time

def main():
    for i in range(3):
        print(f"第 {i+1} 次")
        time.sleep(1)   # 更快的等待时间

if __name__ == "__main__":
    main()