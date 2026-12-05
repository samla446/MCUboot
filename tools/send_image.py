#!/usr/bin/env python3
"""通过串口把固件包发送给设备。

用法:
    python send_image.py COM5 build_ab/mcuboot_ab/zephyr/zephyr.signed.bin

协议:
    magic (4B, 'UPG1') | length (4B LE) | crc32 (4B LE) | payload
"""

import struct
import sys
import time
import zlib

try:
    import serial
except ImportError:
    sys.exit("缺少 pyserial，请先运行: pip install pyserial")

MAGIC = 0x31475055  # 'UPG1' 按小端解释


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit(f"用法: {sys.argv[0]} <串口号> <固件文件>")

    port, path = sys.argv[1], sys.argv[2]
    with open(path, "rb") as f:
        payload = f.read()

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = struct.pack("<III", MAGIC, len(payload), crc)

    print(f"文件: {path}")
    print(f"长度: {len(payload)} 字节, CRC32: 0x{crc:08X}")
    print(f"端口: {port}, 115200 8N1")
    print("发送中 ...")

    with serial.Serial(port, 115200, timeout=0.2) as ser:
        # 1. 敲 's' 触发设备进入接收模式（设备主循环 1 秒才轮询一次串口）
        ser.write(b"s")
        ser.flush()
        print("已发送 's'，等待设备就绪 ...")
        time.sleep(2.0)

        # 2. 发 12 字节头
        ser.write(header)
        ser.flush()
        # 等设备读完头、打印完提示，避免它忙的时候 UART 缓冲溢出
        time.sleep(0.3)

        # 3. 发数据
        ser.write(payload)
        ser.flush()
        print("发送完成，等待设备输出 (8 秒) ...\n")

        deadline = time.time() + 8
        while time.time() < deadline:
            chunk = ser.read(256)
            if chunk:
                sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                sys.stdout.flush()


if __name__ == "__main__":
    main()
