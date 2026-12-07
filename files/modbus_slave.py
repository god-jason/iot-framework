#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
files/modbus_slave.py - Modbus RTU over TCP 从站模拟器

用途：没有真实设备时，为 PC 版网关提供 Modbus 从站应答。
PC 平台 uart1 映射为 TCP 客户端，连接 127.0.0.1:65501，
本脚本在 65501 监听，按 RTU 帧（不含 MBAP）收发。

用法：
    python files/modbus_slave.py
    python files/modbus_slave.py --port 65501 --verbose

数值模拟（每秒变化一次，大波动 + 小波动）：
    temperature  25.0 + ±5.0°C 慢波(60s) + ±0.5°C 快波(4s)
    humidity     60.0 + ±20%   慢波(40s) + ±2%    快波(5s)
    voltage      220.5 + ±10V  慢波(50s) + ±1V    快波(3s)
    current      1.25 + ±0.5A  慢波(30s) + ±0.05A 快波(2s)
    relay        每 2s 翻转一次
    status       3 附近随慢波变化（0..5）

每次客户端连接时数值从默认值重新开始，便于启动自检。

寄存器表（对应 files/1.json）：
    0    temperature int16    0.1°C
    1    humidity    uint16   0.1%
    2-3  voltage     float32  小端字序
    4-5  current     float32  小端字序
    8    relay       uint16   bit0
    9    status      uint16

支持功能码：0x03/0x04 读保持/输入寄存器，0x06 写单寄存器，0x10 写多寄存器。

注意：app-shell 启动时也会尝试监听 65501；请先运行本脚本，
      应用 bind 失败后会自动使用外部模拟器。
"""

import argparse
import math
import socket
import struct
import sys
import time

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 65501
REG_COUNT = 100


def crc16_modbus(data: bytes) -> int:
    """Modbus CRC16（多项式 0xA001，初值 0xFFFF）。"""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 0x0001:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc & 0xFFFF


def float_to_words(value: float):
    """float32 → (低 16 位, 高 16 位)，对应小端字序。"""
    bits = struct.unpack("<I", struct.pack("<f", value))[0]
    return bits & 0xFFFF, (bits >> 16) & 0xFFFF


def wave(step: float, big_amp: float, big_period: float,
         small_amp: float, small_period: float) -> float:
    """慢速大波动 + 快速小波动（step=0 时为 0）。"""
    big = big_amp * math.sin(2.0 * math.pi * step / big_period)
    small = small_amp * math.sin(2.0 * math.pi * step / small_period)
    return big + small


class ModbusSlave:
    def __init__(self, verbose: bool = False):
        self.verbose = verbose
        self._regs = {}          # unit -> list[int]
        self._t0 = time.time()   # 连接建立时刻（数值从默认值开始）

    def log(self, fmt: str, *args):
        if self.verbose:
            print("[slave] " + (fmt % args), flush=True)

    # ------------------------------ 数值模拟 ------------------------------

    def _fill_defaults(self, regs, unit: int):
        regs[0] = 250 + unit                                # 25.0 / 25.1 °C
        regs[1] = 600                                       # 60.0 %
        regs[2], regs[3] = float_to_words(220.5)            # voltage
        regs[4], regs[5] = float_to_words(1.25)             # current
        regs[8] = 1                                         # relay bit0
        regs[9] = 3                                         # status

    def _apply_waves(self, regs, unit: int, step: int):
        """按秒更新：慢波大范围 + 快波小范围。"""
        t = float(step)

        # 温度：25 + 慢波 ±5°C + 快波 ±0.5°C，原始值 0.1°C
        temp = 250 + unit + wave(t, 50.0, 60.0, 5.0, 4.0)
        # 湿度：60 + 慢波 ±20% + 快波 ±2%
        hum = 600 + wave(t, 200.0, 40.0, 20.0, 5.0)
        # 电压：220.5 + 慢波 ±10V + 快波 ±1V
        volt = 220.5 + wave(t, 10.0, 50.0, 1.0, 3.0)
        # 电流：1.25 + 慢波 ±0.5A + 快波 ±0.05A
        cur = 1.25 + wave(t, 0.5, 30.0, 0.05, 2.0)

        regs[0] = max(0, min(0xFFFF, int(round(temp))))
        regs[1] = max(0, min(0xFFFF, int(round(hum))))
        regs[2], regs[3] = float_to_words(volt)
        regs[4], regs[5] = float_to_words(cur)
        regs[8] = 1 if (step % 4) < 2 else 0                # 每 2s 翻转
        regs[9] = max(0, min(5, 3 + int(round(
            2.0 * math.sin(2.0 * math.pi * t / 20.0)))))

    def registers(self, unit: int, step: int = 0):
        regs = self._regs.get(unit)
        if regs is None:
            regs = [0] * REG_COUNT
            self._regs[unit] = regs
            self._fill_defaults(regs, unit)
        self._apply_waves(regs, unit, step)
        return regs

    # ------------------------------ 请求处理 ------------------------------

    def handle_pdu(self, unit: int, fc: int, payload: bytes) -> bytes:
        step = int(time.time() - self._t0)
        regs = self.registers(unit, step)

        if fc in (0x03, 0x04):
            if len(payload) < 4:
                return bytes([fc | 0x80, 0x03])
            start, count = struct.unpack(">HH", payload[:4])
            if count == 0 or count > 125 or start + count > len(regs):
                return bytes([fc | 0x80, 0x03])
            data = b"".join(struct.pack(">H", regs[start + i])
                            for i in range(count))
            self.log("unit=%d fc=0x%02X read start=%d count=%d step=%d",
                     unit, fc, start, count, step)
            return bytes([fc, len(data)]) + data

        if fc == 0x06:
            if len(payload) < 4:
                return bytes([fc | 0x80, 0x03])
            addr, value = struct.unpack(">HH", payload[:4])
            if addr >= len(regs):
                return bytes([fc | 0x80, 0x02])
            regs[addr] = value
            self.log("unit=%d fc=0x06 write addr=%d value=%d",
                     unit, addr, value)
            return bytes([fc]) + payload[:4]

        if fc == 0x10:
            if len(payload) < 5:
                return bytes([fc | 0x80, 0x03])
            start, count, byte_count = struct.unpack(">HHB", payload[:5])
            values = payload[5:5 + byte_count]
            if (count == 0 or count > 123 or byte_count != count * 2 or
                    start + count > len(regs) or len(values) != byte_count):
                return bytes([fc | 0x80, 0x03])
            for i in range(count):
                regs[start + i] = struct.unpack(">H", values[2 * i:2 * i + 2])[0]
            self.log("unit=%d fc=0x10 write start=%d count=%d",
                     unit, start, count)
            return bytes([fc]) + struct.pack(">HH", start, count)

        self.log("unit=%d fc=0x%02X not supported", unit, fc)
        return bytes([fc | 0x80, 0x01])

    def handle_frame(self, frame: bytes) -> bytes:
        """处理一帧 RTU 请求，返回应答帧（含 CRC）；CRC 错误返回空。"""
        if len(frame) < 4:
            return b""
        body, crc_rx = frame[:-2], struct.unpack("<H", frame[-2:])[0]
        if crc16_modbus(body) != crc_rx:
            self.log("crc error, drop frame")
            return b""

        unit, fc = body[0], body[1]
        pdu = self.handle_pdu(unit, fc, body[2:])
        if not pdu:
            return b""
        out = bytes([unit]) + pdu
        return out + struct.pack("<H", crc16_modbus(out))

    # ------------------------------ 连接循环 ------------------------------

    def serve_conn(self, conn: socket.socket):
        conn.settimeout(0.5)
        buf = bytearray()
        while True:
            try:
                chunk = conn.recv(512)
            except socket.timeout:
                continue
            except OSError:
                break
            if not chunk:
                break
            buf.extend(chunk)

            while len(buf) >= 8:
                fc = buf[1]
                if fc in (0x0F, 0x10):
                    if len(buf) < 7:
                        break
                    need = 9 + buf[6]
                elif fc in (0x01, 0x02, 0x03, 0x04, 0x05, 0x06):
                    need = 8
                else:
                    need = 8
                if len(buf) < need:
                    break
                frame = bytes(buf[:need])
                del buf[:need]
                reply = self.handle_frame(frame)
                if reply:
                    conn.sendall(reply)
        conn.close()
        print("[slave] client disconnected", flush=True)

    def serve_forever(self, host: str, port: int):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            srv.bind((host, port))
        except OSError:
            srv.close()
            raise
        srv.listen(1)
        srv.settimeout(0.5)
        print("[slave] listening on %s:%d (Modbus RTU over TCP)" % (host, port),
              flush=True)
        print("[slave] values change every 1s: big wave + small wave",
              flush=True)

        try:
            while True:
                try:
                    conn, addr = srv.accept()
                except socket.timeout:
                    continue
                # 新连接：数值从默认值重新开始，方便对端做启动自检
                self._regs.clear()
                self._t0 = time.time()
                print("[slave] client connected: %s:%d" % addr, flush=True)
                self.serve_conn(conn)
        except KeyboardInterrupt:
            print("\n[slave] stopped", flush=True)
        finally:
            srv.close()


def main():
    parser = argparse.ArgumentParser(
        description="Modbus RTU over TCP 从站模拟器（供网关测试）")
    parser.add_argument("--host", default=DEFAULT_HOST, help="监听地址")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT,
                        help="监听端口（默认 65501，对应 uart1）")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="打印收发帧")
    args = parser.parse_args()

    try:
        ModbusSlave(verbose=args.verbose).serve_forever(args.host, args.port)
    except OSError as exc:
        print("[slave] listen failed: %s" % exc, file=sys.stderr)
        print("[slave] 65501 可能已被 app-shell 内置模拟器占用："
              "请先运行本脚本，再启动 app-shell", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
