"""List, upload and download VoCat MicroSD files through its existing USB port."""
import argparse
import json
import os
from pathlib import Path, PurePosixPath
import tempfile
import time
import zlib

import serial
from serial.tools import list_ports


BLOCK = 16 * 1024


def port_name(explicit):
    if explicit:
        return explicit
    ports = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (0x303A, 0x1001)]
    if len(ports) != 1:
        raise ValueError("请指定 --port COMxx，当前未找到唯一的 Espressif USB 串口")
    return ports[0]


def command(port, op, **fields):
    payload = json.dumps(dict(op=op, **fields), ensure_ascii=False).encode("utf-8") + b"\n"
    if len(payload) > 447:
        raise ValueError("远端路径太长")
    port.write(payload)


def reply(port, expected=None):
    deadline = time.monotonic() + 7
    while time.monotonic() < deadline:
        line = port.read_until(size=1024)
        if not line.endswith(b"\n"):
            continue
        try:
            value = json.loads(line)
        except (UnicodeError, json.JSONDecodeError):
            continue
        if not isinstance(value, dict):
            continue
        if value.get("ok") is False:
            raise OSError(value.get("error", "设备返回失败"))
        if expected is not None and value.get("event") != expected:
            raise OSError(f"设备回执与预期不符（{expected}）")
        return value
    raise TimeoutError("设备未回应。请确认使用数据线，且喵伴已开机、串口未被其他程序占用")


def list_files(port, remote):
    command(port, "list", path=remote)
    while True:
        entry = reply(port)
        if entry.get("event") == "done":
            break
        mark = "目录" if entry["directory"] else f"{entry['size']} B"
        print(f"{entry['name']}\t{mark}")


def upload(port, local, remote, block_size=BLOCK):
    with local.open("rb") as source:
        size = 0
        crc = 0
        for block in iter(lambda: source.read(block_size), b""):
            size += len(block)
            crc = zlib.crc32(block, crc)
        source.seek(0)
        extra = {"block": block_size} if block_size != BLOCK else {}
        command(port, "put", path=remote, size=size, crc=crc, **extra)
        reply(port, "ready")
        remaining = size
        while remaining:
            block = source.read(min(remaining, block_size))
            if not block:
                raise OSError("上传期间源文件发生变化")
            port.write(block)
            remaining -= len(block)
            reply(port, "block" if remaining else "done")
    print(f"已写入 {remote}（{size:,} B）")


def download(port, remote, local, block_size=BLOCK):
    if local.exists():
        raise FileExistsError(f"目标已存在：{local}")
    command(port, "get", path=remote)
    size = reply(port, "download")["size"]
    if not isinstance(size, int) or size < 0:
        raise OSError("设备返回了无效文件大小")
    remaining = size
    crc = 0
    with tempfile.NamedTemporaryFile(dir=local.parent, prefix=".vocat-", delete=False) as temp:
        partial = Path(temp.name)
        try:
            while remaining:
                block = port.read(min(remaining, block_size))
                if not block:
                    raise TimeoutError("下载中断")
                temp.write(block)
                crc = zlib.crc32(block, crc)
                remaining -= len(block)
            if reply(port, "done").get("crc") != crc:
                raise OSError("下载校验失败")
            temp.close()
            if os.name == "nt":
                partial.rename(local)
            else:
                local.hardlink_to(partial)
        finally:
            temp.close()
            partial.unlink(missing_ok=True)
    print(f"已下载 {local}（{size:,} B）")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="COM20 等串口名称。省略时选择唯一匹配的 Espressif 设备")
    actions = parser.add_subparsers(dest="action", required=True)
    actions.add_parser("list").add_argument("remote", nargs="?", default="/sdcard")
    push = actions.add_parser("put")
    push.add_argument("remote_dir")
    push.add_argument("files", nargs="+", type=Path)
    pull = actions.add_parser("get")
    pull.add_argument("remote")
    pull.add_argument("local", nargs="?", type=Path)
    rename = actions.add_parser("rename")
    rename.add_argument("remote")
    rename.add_argument("name")
    args = parser.parse_args()
    try:
        port = serial.Serial(port=None, baudrate=115200, timeout=4, write_timeout=4)
        port.dtr = port.rts = False
        port.port = port_name(args.port)
        with port:
            port.reset_input_buffer()
            port.write(b"\nVOCAT-SD/1\n")
            hello = reply(port, "vocat-sd-1")
            neg_block = hello.get("block", BLOCK)
            block_size = neg_block if isinstance(neg_block, int) and BLOCK <= neg_block <= 65536 else BLOCK
            try:
                if args.action == "list":
                    list_files(port, args.remote)
                elif args.action == "put":
                    for path in args.files:
                        upload(port, path, str(PurePosixPath(args.remote_dir) / path.name), block_size)
                elif args.action == "rename":
                    command(port, "rename", path=args.remote, name=args.name)
                    reply(port, "done")
                else:
                    download(port, args.remote, args.local or Path(PurePosixPath(args.remote).name), block_size)
            finally:
                if port.is_open:
                    try:
                        command(port, "quit")
                    except serial.SerialException:
                        pass
    except (OSError, ValueError, KeyError) as exc:
        parser.exit(1, f"USB 文件传输失败：{exc}\n")


if __name__ == "__main__":
    main()
