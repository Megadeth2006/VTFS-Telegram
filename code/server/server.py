import asyncio
import base64
import errno
import json
import os
import queue
import stat
import struct
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

from telethon import TelegramClient
from telethon.errors import FloodWaitError

#поддержать дискреционную модель доступа и мандатную модель, чтобы работало без sudo, если необходимо
#файловые системы - какие есть


ROOT_INO = 1000
DT_DIR = 4
DT_REG = 8
S_IFDIR = stat.S_IFDIR
S_IFREG = stat.S_IFREG
WAL_PREFIX = "VTFS_WAL:"
RESET_MARKER = "VTFS_RESET"


def load_env(env_path: Path):
    if not env_path.exists():
        return
    for line in env_path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        os.environ.setdefault(k.strip(), v.strip().strip('"').strip("'"))


class TelegramBackend:
    def __init__(self, api_id: int, api_hash: str, chat_target: str, session_path: Path):
        self.api_id = api_id
        self.api_hash = api_hash
        self.chat_target = chat_target
        self.session_path = str(session_path)
        self.loop = asyncio.new_event_loop()
        self.client = None
        self.entity = None
        self.msg_queue = queue.Queue()
        self.stop_event = threading.Event()
        self.worker_thread = None

    def connect_and_replay(self, fs: "VtfsStorage", reset_first: bool = False):
        async def _init():
            self.client = TelegramClient(self.session_path, self.api_id, self.api_hash, loop=self.loop)
            await self.client.start() # type: ignore

            if self.chat_target.lower() == "me":
                self.entity = await self.client.get_entity("me")
            elif self.chat_target.lstrip("-").isdigit():
                await self.client.get_dialogs()
                self.entity = await self.client.get_entity(int(self.chat_target))
            elif self.chat_target.startswith("@"):
                self.entity = await self.client.get_entity(self.chat_target)
            else:
                dialogs = await self.client.get_dialogs()
                matched = next((d.entity for d in dialogs if d.name == self.chat_target), None)
                if matched is None:
                    raise RuntimeError(
                        f"не найден чат/канал '{self.chat_target}'. "
                        "надо приватный канал создать"
                    )
                self.entity = matched

            if reset_first:
                await self.client.send_message(self.entity, f"Разграничитель прошлой истории {RESET_MARKER}") # type: ignore
                print("[TG] отправлен маркер сброса истории VTFS_RESET")
                return

            print("[TG] загрузка истории сообщений из telegram")
            replayed = 0
            async for msg in self.client.iter_messages(self.entity, limit=None, reverse=True): # type: ignore
                text = msg.message or ""
                if RESET_MARKER in text:
                    fs.reset()
                    replayed = 0
                    continue
                for line in text.splitlines():
                    if line.startswith(WAL_PREFIX):
                        payload = json.loads(line[len(WAL_PREFIX):])
                        fs.apply_op(payload, record=False)
                        replayed += 1
            print(f"[TG] восстановлено операций из Telegram {replayed}")

        self.loop.run_until_complete(_init())

        def _sender_loop():
            asyncio.set_event_loop(self.loop)
            while not self.stop_event.is_set() or not self.msg_queue.empty():
                try:
                    text = self.msg_queue.get(timeout=0.2)
                except queue.Empty:
                    continue
                while True:
                    try:
                        self.loop.run_until_complete(self.client.send_message(self.entity, text)) # type: ignore
                        break
                    except FloodWaitError as e:
                        print(f"[TG] FloodWait {e.seconds}s, жду...")
                        self.stop_event.wait(e.seconds + 1)
                    except Exception as e:
                        print(f"[TG] ошибка отправки сообщения: {e}")
                        break
                self.msg_queue.task_done()

        self.worker_thread = threading.Thread(target=_sender_loop, daemon=True)
        self.worker_thread.start()

    def enqueue(self, human_text: str, op_dict: dict):
        msg = f"{human_text}\n{WAL_PREFIX}{json.dumps(op_dict, separators=(',', ':'))}"
        self.msg_queue.put(msg)

    def close(self):
        print("[TG] ожидание доотправки сообщений в telegram")
        self.msg_queue.join()
        self.stop_event.set()
        if self.worker_thread:
            self.worker_thread.join(timeout=5)
        if self.client:
            self.loop.run_until_complete(self.client.disconnect())
        self.loop.close()


class VtfsStorage:
    def __init__(self, tg: TelegramBackend | None = None):
        self.lock = threading.Lock()
        self.tg = tg
        self.nodes = {}
        self.entries = []
        self.next_ino = ROOT_INO + 1
        self.reset()

    def reset(self):
        self.nodes = {
            ROOT_INO: {
                "uid": 0,
                "gid": 0,
                "ino": ROOT_INO,
                "mode": S_IFDIR | 0o777,
                "nlink": 2,
                "data": bytearray(),
            }
        }
        self.entries = []
        self.next_ino = ROOT_INO + 1

    def _find_entry(self, parent_ino: int, name: str):
        for idx, e in enumerate(self.entries):
            if e["parent_ino"] == parent_ino and e["name"] == name:
                return idx, e
        return -1, None

    def _has_children(self, dir_ino: int) -> bool:
        return any(e["parent_ino"] == dir_ino for e in self.entries)

    def _pack_meta(self, node: dict) -> bytes:
        return struct.pack(
            "<QIIQII",
            node["ino"],
            node["mode"],
            node["nlink"],
            len(node["data"]),
            node.get("uid", 0),
            node.get("gid", 0),
        )

    def apply_op(self, op: dict, record: bool = True):
        kind = op["op"]
        if kind == "create":
            ino = op["ino"]
            mode = op["mode"]
            p_ino = op["parent_ino"]
            name = op["name"]
            self.nodes[ino] = {
                "ino": ino,
                "mode": mode,
                "nlink": 2 if stat.S_ISDIR(mode) else 1,
                "data": bytearray(),
                "uid": op.get("uid", 0),
                "gid": op.get("gid", 0),
            }
            self.entries.append({"parent_ino": p_ino, "name": name, "ino": ino})
            if stat.S_ISDIR(mode) and p_ino in self.nodes:
                self.nodes[p_ino]["nlink"] += 1
            if ino >= self.next_ino:
                self.next_ino = ino + 1
            if record and self.tg:
                icon = "MKDIR" if stat.S_ISDIR(mode) else "CREATE"
                self.tg.enqueue(f"{icon} `{name}` (ino={ino}, parent={p_ino})", op)

        elif kind == "unlink":
            idx, e = self._find_entry(op["parent_ino"], op["name"])
            if idx != -1:
                node = self.nodes.get(e["ino"])
                self.entries.pop(idx)
                if node:
                    node["nlink"] = max(0, node["nlink"] - 1)
                    if node["nlink"] == 0:
                        self.nodes.pop(e["ino"], None)
            if record and self.tg:
                self.tg.enqueue(f"UNLINK `{op['name']}` (parent={op['parent_ino']})", op)

        elif kind == "rmdir":
            idx, e = self._find_entry(op["parent_ino"], op["name"])
            if idx != -1:
                self.entries.pop(idx)
                self.nodes.pop(e["ino"], None)
                if op["parent_ino"] in self.nodes:
                    self.nodes[op["parent_ino"]]["nlink"] = max(
                        1, self.nodes[op["parent_ino"]]["nlink"] - 1
                    )
            if record and self.tg:
                self.tg.enqueue(f"RMDIR `{op['name']}` (parent={op['parent_ino']})", op)

        elif kind == "link":
            p_ino = op["parent_ino"]
            name = op["name"]
            t_ino = op["ino"]
            self.entries.append({"parent_ino": p_ino, "name": name, "ino": t_ino})
            if t_ino in self.nodes:
                self.nodes[t_ino]["nlink"] += 1
            if record and self.tg:
                self.tg.enqueue(f"LINK `{name}` -> ino={t_ino} (parent={p_ino})", op)

        elif kind == "truncate":
            node = self.nodes.get(op["ino"])
            if node is not None:
                new_size = op["size"]
                if new_size < len(node["data"]):
                    del node["data"][new_size:]
                elif new_size > len(node["data"]):
                    node["data"].extend(b"\x00" * (new_size - len(node["data"])))
            if record and self.tg:
                self.tg.enqueue(f"TRUNCATE ino={op['ino']} -> size={op['size']}", op)

        elif kind == "write":
            node = self.nodes.get(op["ino"])
            if node is not None:
                raw = base64.b64decode(op["b64"])
                pos = len(node["data"]) if op["append"] else op["pos"]
                end_pos = pos + len(raw)
                if end_pos > len(node["data"]):
                    node["data"].extend(b"\x00" * (end_pos - len(node["data"])))
                node["data"][pos:end_pos] = raw
                if record and self.tg:
                    preview = "".join(
                        chr(b) if 32 <= b <= 126 else "." for b in raw[:80]
                    )
                    self.tg.enqueue(
                        f"WRITE ino={op['ino']} (+{len(raw)}B, total={len(node['data'])}B): `{preview}`",
                        op,
                    )
        elif kind == "setattr":
            node = self.nodes.get(op["ino"])
            if node is not None:
                node["mode"] = op["mode"]
                node["uid"] = op["uid"]
                node["gid"] = op["gid"]
            if record and self.tg:
                self.tg.enqueue(
                    f"SETATTR ino={op['ino']} mode={oct(op['mode'] & 0o777)} uid={op['uid']} gid={op['gid']}",
                    op,
                )

    def init_root(self,uid: int = 0, gid: int = 0):
        with self.lock:
            
            root = self.nodes[ROOT_INO]
            root["uid"] = uid
            root["gid"] = gid
            root["mode"] = S_IFDIR | (0o755 if uid != 0 else 0o777)
            return 0, self._pack_meta(root)

    def lookup(self, parent_ino: int, name: str):
        with self.lock:
            _, e = self._find_entry(parent_ino, name)
            if e is None or e["ino"] not in self.nodes:
                return errno.ENOENT, b""
            return 0, self._pack_meta(self.nodes[e["ino"]])

    def list_dir(self, parent_ino: int, start: int):
        with self.lock:
            children = [e for e in self.entries if e["parent_ino"] == parent_ino]
            sliced = children[max(0, start):]
            chunks = []
            total_len = 4
            emitted = 0
            for e in sliced:
                node = self.nodes.get(e["ino"])
                if not node:
                    continue
                name_b = e["name"].encode("utf-8")[:255]
                rec = struct.pack("<QBB", node["ino"], DT_DIR if stat.S_ISDIR(node["mode"]) else DT_REG, len(name_b)) + name_b
                if total_len + len(rec) > 4096:
                    break
                chunks.append(rec)
                total_len += len(rec)
                emitted += 1
            return 0, struct.pack("<I", emitted) + b"".join(chunks)

    def create(self, parent_ino: int, name: str, mode: int, uid: int = 0, gid: int = 0):
        with self.lock:
            p_node = self.nodes.get(parent_ino)
            if not p_node or not stat.S_ISDIR(p_node["mode"]):
                return errno.ENOENT, b""
            _, existing = self._find_entry(parent_ino, name)
            if existing is not None:
                return errno.EEXIST, b""
            ino = self.next_ino
            self.apply_op(
                {"op": "create", "parent_ino": parent_ino, "name": name, "mode": mode, "uid": uid,
                                "gid": gid, "ino": ino},
                record=True,
                
            )
            
            return 0, self._pack_meta(self.nodes[ino])

    def unlink(self, parent_ino: int, name: str):
        with self.lock:
            _, e = self._find_entry(parent_ino, name)
            if e is None:
                return errno.ENOENT, b""
            node = self.nodes.get(e["ino"])
            if node and stat.S_ISDIR(node["mode"]):
                return errno.EISDIR, b""
            self.apply_op({"op": "unlink", "parent_ino": parent_ino, "name": name}, record=True)
            return 0, b""

    def rmdir(self, parent_ino: int, name: str):
        with self.lock:
            _, e = self._find_entry(parent_ino, name)
            if e is None:
                return errno.ENOENT, b""
            node = self.nodes.get(e["ino"])
            if not node or not stat.S_ISDIR(node["mode"]):
                return errno.ENOTDIR, b""
            if self._has_children(node["ino"]):
                return errno.ENOTEMPTY, b""
            self.apply_op({"op": "rmdir", "parent_ino": parent_ino, "name": name}, record=True)
            return 0, b""

    def link(self, target_ino: int, parent_ino: int, name: str):
        with self.lock:
            p_node = self.nodes.get(parent_ino)
            if not p_node or not stat.S_ISDIR(p_node["mode"]):
                return errno.ENOENT, b""
            _, existing = self._find_entry(parent_ino, name)
            if existing is not None:
                return errno.EEXIST, b""
            t_node = self.nodes.get(target_ino)
            if not t_node:
                return errno.ENOENT, b""
            if stat.S_ISDIR(t_node["mode"]):
                return errno.EPERM, b""
            self.apply_op({"op": "link", "ino": target_ino, "parent_ino": parent_ino, "name": name}, record=True)
            return 0, b""

    def truncate(self, ino: int, size: int):
        with self.lock:
            node = self.nodes.get(ino)
            if not node:
                return errno.ENOENT, b""
            if stat.S_ISDIR(node["mode"]):
                return errno.EISDIR, b""
            self.apply_op({"op": "truncate", "ino": ino, "size": size}, record=True)
            return 0, b""
        
    def setattr(self, ino: int, mode: int, uid: int, gid: int):
        with self.lock:
            node = self.nodes.get(ino)
            if not node:
                return errno.ENOENT, b""
            self.apply_op(
                {"op": "setattr", "ino": ino, "mode": mode, "uid": uid, "gid": gid},
                record=True,
            )
            return 0, b""
        
    def read(self, ino: int, offset: int, length: int):
        with self.lock:
            node = self.nodes.get(ino)
            if not node:
                return errno.ENOENT, b""
            if offset >= len(node["data"]):
                chunk = b""
            else:
                chunk = bytes(node["data"][offset : offset + length])
            return 0, struct.pack("<Q", len(chunk)) + chunk

    def write(self, ino: int, offset: int, append: bool, hex_data: str):
        with self.lock:
            node = self.nodes.get(ino)
            if not node:
                return errno.ENOENT, b""
            raw = bytes.fromhex(hex_data)
            b64 = base64.b64encode(raw).decode("ascii")
            self.apply_op(
                {"op": "write", "ino": ino, "pos": offset, "append": append, "b64": b64},
                record=True,
            )
            return 0, struct.pack("<Q", len(node["data"]))


STORAGE: VtfsStorage = None


class VtfsHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, format, *args):
        print(f"[http] {format % args}")

    def do_GET(self):
        parsed = urlparse(self.path)
        params = parse_qs(parsed.query, keep_blank_values=True)
        arg = lambda k, default="": params.get(k, [default])[0]

        method = parsed.path.removeprefix("/api/")
        status, payload = 0, b""

        try:
            if method == "init_root":
                status, payload = STORAGE.init_root(int(arg("uid", "0")), int(arg("gid", "0")))
            elif method == "lookup":
                status, payload = STORAGE.lookup(int(arg("parent_ino")), arg("name"))
            elif method == "list":
                status, payload = STORAGE.list_dir(int(arg("parent_ino")), int(arg("start", "0")))
            elif method == "create":
                status, payload = STORAGE.create(int(arg("parent_ino")), arg("name"), int(arg("mode")), int(arg("uid", "0")), int(arg("gid", "0")),
                                                 )
            elif method == "unlink":
                status, payload = STORAGE.unlink(int(arg("parent_ino")), arg("name"))
            elif method == "rmdir":
                status, payload = STORAGE.rmdir(int(arg("parent_ino")), arg("name"))
            elif method == "link":
                status, payload = STORAGE.link(int(arg("ino")), int(arg("parent_ino")), arg("name"))
            elif method == "truncate":
                status, payload = STORAGE.truncate(int(arg("ino")), int(arg("size")))
            elif method == "read":
                status, payload = STORAGE.read(int(arg("ino")), int(arg("offset")), int(arg("len")))
            elif method == "write":
                status, payload = STORAGE.write(
                    int(arg("ino")), int(arg("offset")), arg("append") == "1", arg("data")
                )
            elif method == "setattr":
                status, payload = STORAGE.setattr(int(arg("ino")), int(arg("mode")), int(arg("uid")), int(arg("gid")))
            else:
                status, payload = errno.ENOSYS, b""
        except Exception as e:
            print(f"[http] error in {method}: {e}")
            status, payload = errno.EIO, b""

        body = struct.pack("<q", status) + payload
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True


def main():
    global STORAGE
    base_dir = Path(__file__).resolve().parent
    load_env(base_dir / ".env")

    reset_flag = "--reset" in sys.argv
    api_id = os.environ.get("API_ID", "").strip()
    api_hash = os.environ.get("API_HASH", "").strip()
    tg_chat = os.environ.get("TG_CHAT", "me").strip() or "me"

    tg = None
    if api_id and api_hash and "--no-tg" not in sys.argv:
        tg = TelegramBackend(int(api_id), api_hash, tg_chat, base_dir / "vtfs_tg.session")
        STORAGE = VtfsStorage(tg)
        tg.connect_and_replay(STORAGE, reset_first=reset_flag)
    else:
        print("[warning] API_ID/API_HASH не заданы - запуск в локальном ram-режиме без telegram")
        STORAGE = VtfsStorage(None)

    server = ThreadingHTTPServer(("0.0.0.0", 8080), VtfsHandler)
    print("[http] Сервер запущен на 0.0.0.0:8080 \nCtrl+C для остановки")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[http] остановка сервера")
    finally:
        server.server_close()
        if tg:
            tg.close()


if __name__ == "__main__":
    main()