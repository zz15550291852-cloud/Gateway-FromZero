"""以太网远程 OTA 固件推送服务器（TCP 6000 停等分块协议 + 可选 MQTT 一键触发）。

运行示例（使用项目虚拟环境）：
  .venv-mqtt/Scripts/python.exe tools/ota_server.py --bin Debug/Gateway_FromZero_v1_1_1.bin --version 1.1.1 --trigger-mqtt
"""

import argparse
from pathlib import Path
import socket
import struct
import sys
import threading
import time
import zlib

DEFAULT_HOST = "192.168.10.100"
DEFAULT_PORT = 6000
MQTT_PORT = 1883
CMD_TOPIC = "gw/01/cmd"
STATUS_TOPIC = "gw/01/status"

OTA_APP_ADDR = 0x08010000
OTA_APP_MAX_SIZE = 512 * 1024
OTA_MIN_IMAGE_SIZE = 1024
CHUNK_SIZE = 256

MAGIC_REQ = b"OTAR"
MAGIC_HDR = b"OTAH"
MAGIC_GET = b"GETC"
MAGIC_DATA = b"DATA"
MAGIC_DONE = b"DONE"
MAGIC_FAIL = b"FAIL"


def parse_version(text: str) -> int:
    parts = [int(x) for x in text.strip().split(".")]
    if len(parts) != 3 or any(p < 0 or p > 255 for p in parts):
        raise ValueError(f"版本号格式应为 X.Y.Z，收到: {text}")
    return (parts[0] << 16) | (parts[1] << 8) | parts[2]


def validate_app_bin(data: bytes):
    if len(data) < OTA_MIN_IMAGE_SIZE or len(data) > OTA_APP_MAX_SIZE:
        raise ValueError(f"固件长度 {len(data)} 超出允许范围 [{OTA_MIN_IMAGE_SIZE}, {OTA_APP_MAX_SIZE}]")
    sp, reset = struct.unpack_from("<II", data, 0)
    if not (0x20000400 <= sp <= 0x20020000 and (sp & 0x3) == 0):
        raise ValueError(f"固件主栈指针 SP 非法: 0x{sp:08X}")
    if not (OTA_APP_ADDR <= reset < OTA_APP_ADDR + OTA_APP_MAX_SIZE and (reset & 0x1) == 1):
        raise ValueError(f"固件 Reset_Handler 地址不在 App 分区 (0x08010000+): 0x{reset:08X}")
    return sp, reset


def recv_exact(conn: socket.socket, size: int) -> bytes:
    buf = bytearray()
    while len(buf) < size:
        chunk = conn.recv(size - len(buf))
        if not chunk:
            raise ConnectionError("对端关闭连接")
        buf.extend(chunk)
    return bytes(buf)


def build_header(version: int, image_data: bytes) -> bytes:
    image_crc = zlib.crc32(image_data) & 0xFFFFFFFF
    body = struct.pack("<4sIIII", MAGIC_HDR, version, len(image_data), image_crc, CHUNK_SIZE)
    hdr_crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", hdr_crc)


def handle_client(conn: socket.socket, addr, image_data: bytes, version: int) -> str:
    conn.settimeout(10.0)
    print(f"\n[OTA-SRV] 板子已连接: {addr}")
    try:
        req = recv_exact(conn, 4)
        if req != MAGIC_REQ:
            raise ValueError(f"非法握手头: {req!r}")

        hdr_pkt = build_header(version, image_data)
        conn.sendall(hdr_pkt)
        total = len(image_data)
        print(f"[OTA-SRV] 已发送固件头: size={total}B, CRC32=0x{zlib.crc32(image_data) & 0xFFFFFFFF:08X}")

        t0 = time.monotonic()
        while True:
            cmd = recv_exact(conn, 4)
            if cmd == MAGIC_DONE:
                dt = time.monotonic() - t0
                print(f"\n[OTA-SRV] 收到 DONE，板子校验全包通过并准备重启！总耗时 {dt:.2f}s")
                return "done"
            if cmd == MAGIC_FAIL:
                print("\n[OTA-SRV] 收到 FAIL，板子主动中止 OTA。")
                return "fail"
            if cmd != MAGIC_GET:
                raise ValueError(f"未知请求指令: {cmd!r}")

            offset, length = struct.unpack("<II", recv_exact(conn, 8))
            if length == 0 or length > CHUNK_SIZE or offset + length > total:
                raise ValueError(f"非法块请求: offset={offset}, length={length}")

            payload = image_data[offset:offset + length]
            chunk_crc = zlib.crc32(payload) & 0xFFFFFFFF
            pkt = struct.pack("<4sII", MAGIC_DATA, offset, chunk_crc) + payload
            conn.sendall(pkt)

            done_bytes = offset + length
            pct = done_bytes * 100.0 / total
            sys.stdout.write(f"\r[OTA-SRV] 推送进度: {done_bytes}/{total} B ({pct:5.1f}%)")
            sys.stdout.flush()
    except (ConnectionError, TimeoutError, OSError) as exc:
        print(f"\n[OTA-SRV] 连接断开 ({exc})，等待板子断点重连...")
        return "disconnect"


def trigger_mqtt_ota(host: str, port: int, ota_port: int, stop_event: threading.Event):
    import paho.mqtt.client as mqtt

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"ota-trigger-{time.time_ns()}")

    def on_connect(c, _u, _f, reason, _p):
        if reason.is_failure:
            print(f"[MQTT] 连接失败: {reason}")
            return
        c.subscribe(STATUS_TOPIC, qos=0)
        cmd = f"OTA {ota_port}"
        c.publish(CMD_TOPIC, cmd, qos=0)
        print(f"[MQTT] 已向 {CMD_TOPIC} 下发指令: {cmd}")

    def on_message(_c, _u, msg):
        text = msg.payload.decode("utf-8", errors="replace").strip()
        print(f"[MQTT STATUS] {text}")

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(host, port, keepalive=30)
    client.loop_start()
    try:
        while not stop_event.is_set():
            time.sleep(0.1)
    finally:
        client.disconnect()
        client.loop_stop()


def serve_once(host: str, port: int, image_data: bytes, version: int, trigger_mqtt: bool, mqtt_port: int):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((host, port))
    srv.listen(1)
    srv.settimeout(1.0)
    print(f"[OTA-SRV] 正在监听 {host}:{port} ...")

    stop_event = threading.Event()
    mqtt_thread = None
    if trigger_mqtt:
        mqtt_thread = threading.Thread(
            target=trigger_mqtt_ota,
            args=(host, mqtt_port, port, stop_event),
            daemon=True,
        )
        mqtt_thread.start()

    try:
        reconnects = 0
        deadline = time.monotonic() + 120.0
        while time.monotonic() < deadline:
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            with conn:
                status = handle_client(conn, addr, image_data, version)
            if status == "done":
                # 留出一点时间打印板子随后通过 MQTT 上报的 REBOOT 状态
                if trigger_mqtt:
                    time.sleep(0.8)
                return 0
            if status == "fail":
                return 1
            reconnects += 1
            if reconnects > 5:
                print("[OTA-SRV] 超过最大重连次数 (5)，中止推送。")
                return 1
        print("[OTA-SRV] OTA 推送总超时 (120s)。")
        return 1
    finally:
        stop_event.set()
        if mqtt_thread is not None:
            mqtt_thread.join(timeout=1.0)
        srv.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True, help="待推送的 App .bin 文件路径")
    parser.add_argument("--version", default="1.1.1", help="固件版本号 X.Y.Z（默认 1.1.1）")
    parser.add_argument("--host", default=DEFAULT_HOST)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--mqtt-port", type=int, default=MQTT_PORT)
    parser.add_argument("--trigger-mqtt", action="store_true", help="启动服务后自动通过 MQTT 下发 OTA 指令")
    args = parser.parse_args()

    image_path = Path(args.bin)
    image_data = image_path.read_bytes()
    sp, reset = validate_app_bin(image_data)
    ver = parse_version(args.version)
    print(
        f"[OTA-SRV] 载入镜像 {image_path.name}: version={args.version}, "
        f"size={len(image_data)}B, SP=0x{sp:08X}, Reset=0x{reset:08X}"
    )
    sys.exit(serve_once(args.host, args.port, image_data, ver, args.trigger_mqtt, args.mqtt_port))


if __name__ == "__main__":
    main()
