#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
tg_bridge.py — «جسر الإشارة» بين أداة Aflatoon (NTgCalls على الآيفون) وتيليجرام.

الفكرة: الصوت يخرج من الآيفون مباشرة إلى خوادم تيليجرام (مسار الوسائط بلا وسيط = أقل تأخير).
الجسر لا يمرّر الصوت إطلاقاً؛ فقط يحمل رسائل MTProto التي لا تستطيع الأداة تنفيذها (لا توجد فيها
مكتبة MTProto): طلب phone.JoinGroupCall وقراءة UpdateGroupCallConnection — بنفس منطق
pytgcalls/mtproto/pyrogram_bridge.py من مشروع tgcalls المرفوع.

التشغيل (على حاسوبك أو VPS، ليس على الآيفون):
    pip install pyrogram tgcrypto          # أو kurigram: إصدار يدعم UpdateGroupCallConnection
    python3 tg_bridge.py --api-id 123 --api-hash abc --session my_account --port 7788
ثم في الأداة: عنوان الجسر  IP:7788#الرمز  (يُطبع الرمز عند التشغيل).

للتجربة بلا تيليجرام:  python3 tg_bridge.py --dry-run --port 7788

بروتوكول الأسطر (النصوص الحرة Base64):
  الأداة→الجسر : HELLO 1 [token] | JOIN <chat> <payload> | LEAVE | MUTE 0/1 | PING <n>
  الجسر→الأداة : HELLO 1 <name> | PARAMS <b64> | OK | ERR <b64> | STATE <b64> | PONG <n>

تحذير أمني: الجسر يتحكم بحساب تيليجرام مسجَّل الدخول. لذلك يرفض الاستماع خارج 127.0.0.1
بدون رمز سري (يولّد رمزاً تلقائياً)، ويقبل اتصالاً واحداً فقط في كل مرة.
"""
import argparse
import asyncio
import base64
import hmac
import json
import secrets
import sys

PROTO = "1"


def b64e(s: str) -> str:
    return base64.b64encode(s.encode("utf-8")).decode("ascii")


def b64d(s: str) -> str:
    return base64.b64decode(s.encode("ascii")).decode("utf-8")


class BridgeError(Exception):
    pass


class DryRunBackend:
    """بديل للاختبار: لا يتصل بتيليجرام. يعيد params يمكن التحقق منها."""
    name = "dry-run"

    def __init__(self):
        self.muted = None
        self.joined = False

    async def start(self):
        pass

    async def join(self, chat_ref: str, payload: str) -> str:
        if not payload:
            raise BridgeError("payload فارغ")
        self.joined = True
        ssrc = None
        try:
            ssrc = json.loads(payload).get("ssrc")
        except Exception:
            pass
        return json.dumps({"dry_run": True, "chat": chat_ref, "payload_len": len(payload), "ssrc": ssrc})

    async def leave(self):
        self.joined = False

    async def mute(self, muted: bool):
        self.muted = muted


class PyrogramBackend:
    """الانضمام الحقيقي. يعتمد على Pyrogram/Kurigram (يلزم طبقة تحوي UpdateGroupCallConnection)."""
    name = "pyrogram"

    def __init__(self, api_id, api_hash, session, invite_hash=None):
        from pyrogram import Client  # استيراد متأخر كي يعمل --dry-run بدون المكتبة
        self.client = Client(session, api_id=api_id, api_hash=api_hash)
        self.invite_hash = invite_hash
        self.call = None
        self.join_as = None
        self.ssrc = None
        self._conn_future = None

    async def start(self):
        from pyrogram.handlers import RawUpdateHandler
        from pyrogram.raw import types
        await self.client.start()

        async def on_raw(_, update, users, chats):
            if isinstance(update, types.UpdateGroupCallConnection) and self._conn_future \
                    and not self._conn_future.done():
                self._conn_future.set_result(update.params.data)

        self.client.add_handler(RawUpdateHandler(on_raw), group=-100)

    async def _resolve_call(self, chat_ref):
        from pyrogram.raw import functions
        from pyrogram.raw.types import InputPeerChannel, InputPeerChat
        ref = int(chat_ref) if chat_ref.lstrip("-").isdigit() else chat_ref
        peer = await self.client.resolve_peer(ref)
        if isinstance(peer, InputPeerChannel):
            full = (await self.client.invoke(functions.channels.GetFullChannel(channel=peer))).full_chat
        elif isinstance(peer, InputPeerChat):
            full = (await self.client.invoke(functions.messages.GetFullChat(chat_id=peer.chat_id))).full_chat
        else:
            raise BridgeError("المرجع ليس مجموعة/قناة")
        if not getattr(full, "call", None):
            raise BridgeError("لا توجد محادثة صوتية نشطة في هذه المحادثة")
        join_as = getattr(full, "groupcall_default_join_as", None)
        if join_as is not None:
            from pyrogram.utils import get_peer_id
            join_as = await self.client.resolve_peer(get_peer_id(join_as))
        else:
            join_as = await self.client.resolve_peer((await self.client.get_me()).id)
        return full.call, join_as

    async def join(self, chat_ref: str, payload: str) -> str:
        from pyrogram.raw import functions, types
        self.call, self.join_as = await self._resolve_call(chat_ref)
        try:
            self.ssrc = int(json.loads(payload)["ssrc"])
        except Exception:
            self.ssrc = None   # المغادرة ستعتمد على إغلاق الاتصال
        loop = asyncio.get_running_loop()
        self._conn_future = loop.create_future()
        resp = await self.client.invoke(functions.phone.JoinGroupCall(
            call=self.call, join_as=self.join_as, invite_hash=self.invite_hash,
            params=types.DataJSON(data=payload), muted=False, video_stopped=True))
        # الرد نفسه قد يحمل UpdateGroupCallConnection (كما في pyrogram_bridge.py الأصلي)
        for u in getattr(resp, "updates", []):
            if isinstance(u, types.UpdateGroupCallConnection) and not self._conn_future.done():
                self._conn_future.set_result(u.params.data)
        await self.client.handle_updates(resp)
        try:
            return await asyncio.wait_for(self._conn_future, 20)
        except asyncio.TimeoutError:
            raise BridgeError("لم يصل UpdateGroupCallConnection من تيليجرام")

    async def leave(self):
        from pyrogram.raw import functions
        if self.call is not None and self.ssrc is not None:
            try:
                resp = await self.client.invoke(functions.phone.LeaveGroupCall(call=self.call, source=self.ssrc))
                await self.client.handle_updates(resp)
            except Exception as e:  # noqa: BLE001
                print("leave:", e, file=sys.stderr)
        self.call = None

    async def mute(self, muted: bool):
        from pyrogram.raw import functions
        if self.call is None:
            raise BridgeError("لا توجد مكالمة")
        resp = await self.client.invoke(functions.phone.EditGroupCallParticipant(
            call=self.call, participant=self.join_as, muted=muted))
        await self.client.handle_updates(resp)


class Bridge:
    def __init__(self, backend, token):
        self.backend = backend
        self.token = token
        self.busy = False

    async def handle(self, reader, writer):
        peer = writer.get_extra_info("peername")
        if self.busy:
            writer.write(f"ERR {b64e('الجسر مشغول باتصال آخر')}\n".encode())
            await writer.drain(); writer.close(); return
        self.busy = True
        print("اتصال من", peer)
        authed = False
        joined = False

        async def send(line):
            writer.write((line + "\n").encode("utf-8"))
            await writer.drain()

        try:
            while True:
                raw = await reader.readline()
                if not raw:
                    break
                parts = raw.decode("utf-8", "replace").strip().split(" ")
                cmd = parts[0]
                try:
                    if cmd == "HELLO":
                        if self.token:
                            given = b64d(parts[2]) if len(parts) > 2 else ""
                            if not hmac.compare_digest(given, self.token):
                                await send(f"ERR {b64e('رمز غير صحيح')}")
                                break
                        authed = True
                        await send(f"HELLO {PROTO} {b64e(self.backend.name)}")
                    elif not authed:
                        await send(f"ERR {b64e('أرسل HELLO أولاً')}")
                        break
                    elif cmd == "JOIN":
                        chat, payload = b64d(parts[1]), b64d(parts[2])
                        await send(f"STATE {b64e('انضمام إلى ' + chat)}")
                        params = await self.backend.join(chat, payload)
                        joined = True
                        await send(f"PARAMS {b64e(params)}")
                    elif cmd == "LEAVE":
                        await self.backend.leave(); joined = False
                        await send("OK")
                    elif cmd == "MUTE":
                        await self.backend.mute(parts[1] == "1")
                        await send("OK")
                    elif cmd == "PING":
                        await send(f"PONG {parts[1]}")
                    else:
                        await send(f"ERR {b64e('أمر غير معروف: ' + cmd)}")
                except BridgeError as e:
                    await send(f"ERR {b64e(str(e))}")
                except Exception as e:  # noqa: BLE001
                    await send(f"ERR {b64e(type(e).__name__ + ': ' + str(e))}")
        finally:
            if joined:
                try:
                    await self.backend.leave()
                except Exception:  # noqa: BLE001
                    pass
            self.busy = False
            writer.close()
            print("انتهى الاتصال", peer)


async def amain(args):
    if args.dry_run:
        backend = DryRunBackend()
    else:
        if not (args.api_id and args.api_hash):
            sys.exit("يلزم --api-id و --api-hash (من my.telegram.org) أو استخدم --dry-run")
        backend = PyrogramBackend(args.api_id, args.api_hash, args.session, args.invite_hash)
    await backend.start()

    token = args.token
    loopback = args.bind in ("127.0.0.1", "localhost", "::1")
    if not loopback and not token:
        if args.insecure:
            print("⚠️  تشغيل بدون رمز على واجهة شبكة: أي جهاز على الشبكة يستطيع استخدام حسابك!")
        else:
            token = secrets.token_urlsafe(9)
            print(f"تم توليد رمز سري تلقائياً. في الأداة اكتب:  IP_الحاسوب:{args.port}#{token}")
    bridge = Bridge(backend, token)
    server = await asyncio.start_server(bridge.handle, args.bind, args.port)
    print(f"الجسر يعمل على {args.bind}:{args.port} (backend={backend.name})", flush=True)
    async with server:
        await server.serve_forever()


def main():
    ap = argparse.ArgumentParser(description="جسر إشارة Aflatoon ↔ تيليجرام")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=7788)
    ap.add_argument("--token", default=None)
    ap.add_argument("--insecure", action="store_true", help="السماح بلا رمز على واجهة شبكة (لا يُنصح)")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--api-id", type=int)
    ap.add_argument("--api-hash")
    ap.add_argument("--session", default="aflatoon_bridge")
    ap.add_argument("--invite-hash", default=None)
    args = ap.parse_args()
    try:
        asyncio.run(amain(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
