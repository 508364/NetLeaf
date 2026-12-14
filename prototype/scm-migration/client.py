"""SCM_RIGHTS 迁移原型的验证客户端（配合 scm_mig.c 使用）。

用法：
    gcc -O2 -o scm_mig scm_mig.c && ./scm_mig &
    python3 client.py

判据：fail=0 即连接全程无中断、无错配（A 处理 -> 迁移 -> B 接管全程无感知）。
"""
import socket
import time

PORT = 19801
DUR = 3.0

socks = []
for i in range(2):
    s = socket.create_connection(("127.0.0.1", PORT), 2)
    s.settimeout(0.3)
    socks.append(s)

ok = fail = 0
t_end = time.time() + DUR
seq = 0
while time.time() < t_end:
    for s in socks:
        seq += 1
        msg = f"ping{seq}".encode()
        try:
            s.sendall(msg)
            d = s.recv(4096)
            if d == msg:
                ok += 1
            else:
                fail += 1
                print("MISMATCH", repr(d))
        except Exception:
            fail += 1
    time.sleep(0.02)

print(f"client: ok={ok} fail={fail}")
for s in socks:
    s.close()
