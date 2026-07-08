import asyncio
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any, Dict, Optional
from uuid import uuid4
import os
import random
import re
import subprocess
import json


from dotenv import load_dotenv
from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field

from .database import clear_demo_data, get_conn, init_db, now_iso, row_to_dict, rows_to_list
from .deepseek_client import call_deepseek, build_workout_prompt
from .tts_client import clean_text_for_speech, generate_wav_with_windows_sapi

load_dotenv()

ROOT_DIR = Path(__file__).resolve().parents[2]
FRONTEND_DIR = ROOT_DIR / "frontend"
AUDIO_DIR = ROOT_DIR / "audio_cache"
AUDIO_DIR.mkdir(parents=True, exist_ok=True)

app = FastAPI(title="智能哑铃训练平台", version="0.6.17-voice-action-feedback")
app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],
    allow_credentials=True,
    allow_methods=["*"],
    allow_headers=["*"],
)

# =========================================================
# 演示模式说明
# =========================================================
# 当前项目没有登录、设备绑定、身份识别。
# 因此后端采用“单设备、单用户、单次训练会话”逻辑：
# 1. 服务器启动后默认清空旧训练数据；
# 2. ESP32 开始训练时创建 current_session_id；
# 3. 实时数据、单次动作、训练总结都归到 current_session_id；
# 4. 训练问答只基于 current_session_id 或最近一次完成训练，不混用旧数据。

DEMO_RESET_ON_START = os.getenv("DEMO_RESET_ON_START", "true").strip().lower() in {"1", "true", "yes", "on"}
SERVER_RUN_ID = datetime.now().strftime("RUN%Y%m%d%H%M%S")
current_session_id: Optional[str] = None
live_seq: int = 0
# 本次服务器运行期间真正收到过 ESP32 数据的设备。
# 只用这个运行时表判断在线，避免数据库旧 last_seen 造成网页先假在线、几秒后又离线。
runtime_devices: Dict[str, Dict[str, Any]] = {}
# 网页演示模式运行标记：仅影响网页显示和模拟数据，不影响 ESP32 真设备上传。
demo_mode_active: bool = False
latest_voice_command: Dict[str, Any] = {
    "recognized_text": "",
    "stt_ok": False,
    "stt_engine": "",
    "stt_error": "",
    "wake_ok": False,
    "wake_word": "",
    "action": "none",
    "reply": "等待语音指令",
    "audio_ready": False,
    "audio_error": "",
    "updated_at": "",
}

# 设备在线判定：只有收到 ESP32 真实心跳/实时数据后才算在线。
# 沿用 V4 约 3s 心跳节奏；超过 20s 无任何设备数据才判离线，避免服务器刚启动时“假在线”。
DEVICE_ONLINE_TIMEOUT_SEC = int(os.getenv("DEVICE_ONLINE_TIMEOUT_SEC", "20"))



class LiveWebSocketManager:
    """把 ESP32 上传到后端的最新状态，立即推送给网页端。"""

    def __init__(self) -> None:
        self.active: set[WebSocket] = set()
        self.lock = asyncio.Lock()

    async def connect(self, websocket: WebSocket) -> None:
        await websocket.accept()
        async with self.lock:
            self.active.add(websocket)

    async def disconnect(self, websocket: WebSocket) -> None:
        async with self.lock:
            self.active.discard(websocket)

    async def broadcast(self, message: Dict[str, Any]) -> None:
        async with self.lock:
            clients = list(self.active)
        if not clients:
            return

        dead: list[WebSocket] = []
        for ws in clients:
            try:
                await ws.send_json(message)
            except Exception:
                dead.append(ws)
        if dead:
            async with self.lock:
                for ws in dead:
                    self.active.discard(ws)


ws_manager = LiveWebSocketManager()


def push_ws(event: str, payload: Dict[str, Any]) -> None:
    """同步 HTTP 接口里调用：把更新丢给主事件循环异步发送，不能阻塞 ESP32 上传。"""
    loop = getattr(app.state, "main_loop", None)
    if loop is None:
        return
    message = {
        "event": event,
        "time": now_iso(),
        "run_id": SERVER_RUN_ID,
        **payload,
    }
    asyncio.run_coroutine_threadsafe(ws_manager.broadcast(message), loop)


def normalize_device_rows(devices: list[Dict[str, Any]]) -> list[Dict[str, Any]]:
    """
    在线状态只相信“本次后端运行期间收到过 ESP32 心跳/实时数据”。
    数据库 last_seen 只用于保存展示，不再用于启动后的在线判断，避免假在线。
    """
    now = datetime.now()
    out: list[Dict[str, Any]] = []
    seen_ids: set[str] = set()

    for raw in devices:
        d = dict(raw)
        device_id = str(d.get("device_id") or "dumbbell_001")
        seen_ids.add(device_id)
        rt = runtime_devices.get(device_id)

        if rt:
            d.update(rt)
            last_seen = str(rt.get("last_seen") or "")
            try:
                last = datetime.fromisoformat(last_seen)
                online = (now - last) < timedelta(seconds=DEVICE_ONLINE_TIMEOUT_SEC)
            except Exception:
                online = False
        else:
            # 没有本次运行的心跳，就算数据库里有旧时间，也显示为离线本地模式。
            online = False
            d["last_seen"] = ""

        d["online"] = 1 if online else 0
        d["mode"] = "online" if online else "offline"
        d["mode_text"] = "在线云端模式" if online else "离线本地模式"
        d["online_timeout_sec"] = DEVICE_ONLINE_TIMEOUT_SEC
        out.append(d)

    # 万一运行时收到了某个设备，但数据库还没查出来，也补到返回结果里。
    for device_id, rt in runtime_devices.items():
        if device_id in seen_ids:
            continue
        d = dict(rt)
        try:
            last = datetime.fromisoformat(str(d.get("last_seen") or ""))
            online = (now - last) < timedelta(seconds=DEVICE_ONLINE_TIMEOUT_SEC)
        except Exception:
            online = False
        d["online"] = 1 if online else 0
        d["mode"] = "online" if online else "offline"
        d["mode_text"] = "在线云端模式" if online else "离线本地模式"
        d["online_timeout_sec"] = DEVICE_ONLINE_TIMEOUT_SEC
        out.append(d)

    return out


def read_devices() -> list[Dict[str, Any]]:
    with get_conn() as conn:
        rows = conn.execute("SELECT * FROM device_status ORDER BY last_seen DESC").fetchall()
    return normalize_device_rows(rows_to_list(rows))


def touch_device(device_id: str, device_name: str = "ESP32-S3 智能哑铃", battery: int = 100,
                 firmware_version: str = "v0.1.0", ip: str = "") -> None:
    """心跳和实时数据都会刷新 last_seen，让网页能更快判断在线/离线。"""
    seen_at = now_iso()
    runtime_devices[device_id] = {
        "device_id": device_id,
        "device_name": device_name,
        "online": 1,
        "battery": battery,
        "firmware_version": firmware_version,
        "ip": ip,
        "last_seen": seen_at,
    }
    with get_conn() as conn:
        conn.execute(
            """
            INSERT INTO device_status(device_id, device_name, online, battery, firmware_version, ip, last_seen)
            VALUES (?, ?, 1, ?, ?, ?, ?)
            ON CONFLICT(device_id) DO UPDATE SET
                device_name=excluded.device_name,
                online=1,
                battery=excluded.battery,
                firmware_version=excluded.firmware_version,
                ip=COALESCE(NULLIF(excluded.ip, ''), device_status.ip),
                last_seen=excluded.last_seen
            """,
            (device_id, device_name, battery, firmware_version, ip, seen_at),
        )
        conn.commit()


def default_live_state() -> Dict[str, Any]:
    return {
        "run_id": SERVER_RUN_ID,
        "seq": live_seq,
        "device_id": "dumbbell_001",
        "session_id": current_session_id or "",
        "exercise": "biceps_curl",
        "rep_count": 0,
        "valid_count": 0,
        "current_angle": 0,
        "speed_state": "idle",
        "range_state": "idle",
        "stability_score": 0,
        "current_error": "none",
        "status": "waiting",
        "run_mode": "offline",
        "mode_text": "离线本地模式",
        "updated_at": now_iso(),
    }


live_state: Dict[str, Any] = default_live_state()


class HeartbeatIn(BaseModel):
    device_id: str = "dumbbell_001"
    device_name: str = "ESP32-S3 智能哑铃"
    battery: int = 100
    firmware_version: str = "v0.1.0"
    ip: str = ""


class ProfileIn(BaseModel):
    name: str = "体验用户"
    height: float = 170
    weight: float = 65
    age: int = 20
    goal: str = "增肌塑形"
    level: str = "新手"
    dumbbell_weight: float = 5


class WorkoutStartIn(BaseModel):
    device_id: str = "dumbbell_001"
    exercise: str = "biceps_curl"


class VoiceConfigIn(BaseModel):
    wake_word: str = "智能哑铃"


class LiveStateIn(BaseModel):
    device_id: str = "dumbbell_001"
    session_id: str = ""
    exercise: str = "biceps_curl"
    rep_count: int = 0
    valid_count: int = 0
    current_angle: float = 0
    speed_state: str = "normal"
    range_state: str = "normal"
    stability_score: float = 0
    current_error: str = "none"
    status: str = "training"
    run_mode: str = "online"
    mode_text: str = "在线云端模式"


class RepRecordIn(BaseModel):
    session_id: str = ""
    rep_index: int
    duration: float = 0
    up_time: float = 0
    down_time: float = 0
    max_angle: float = 0
    min_angle: float = 0
    range_score: float = 0
    speed_score: float = 0
    stability_score: float = 0
    error_type: str = "none"


class WorkoutFinishIn(BaseModel):
    device_id: str = "dumbbell_001"
    session_id: str = ""
    exercise: str = "biceps_curl"
    start_time: Optional[str] = None
    end_time: Optional[str] = None
    total_reps: int = 0
    valid_reps: int = 0
    overall_score: float = 0
    range_score: float = 0
    speed_score: float = 0
    stability_score: float = 0
    avg_up_time: float = 0
    avg_down_time: float = 0
    error_range_not_enough: int = 0
    error_down_too_fast: int = 0
    error_shake_too_much: int = 0
    main_problem: str = ""
    generate_ai: bool = True


class ChatIn(BaseModel):
    message: str = Field(..., min_length=1)


# ------------------------- 工具函数 -------------------------

def new_session_id(prefix: str = "S") -> str:
    return f"{prefix}{datetime.now().strftime('%Y%m%d%H%M%S')}_{uuid4().hex[:6]}"


def set_current_session(session_id: str) -> None:
    global current_session_id, live_state
    current_session_id = session_id
    live_state["session_id"] = session_id
    live_state["run_id"] = SERVER_RUN_ID
    live_state["updated_at"] = now_iso()


def get_latest_finished_session() -> Optional[Dict[str, Any]]:
    with get_conn() as conn:
        if current_session_id:
            row = conn.execute("SELECT * FROM workout_session WHERE session_id=?", (current_session_id,)).fetchone()
            if row:
                return row_to_dict(row)
        row = conn.execute("SELECT * FROM workout_session ORDER BY created_at DESC LIMIT 1").fetchone()
        return row_to_dict(row)


def get_current_context_for_ai() -> Dict[str, Any]:
    with get_conn() as conn:
        profile = row_to_dict(conn.execute("SELECT * FROM user_profile WHERE id=1").fetchone()) or {}
        session = None
        reps = []
        if current_session_id:
            session = row_to_dict(conn.execute("SELECT * FROM workout_session WHERE session_id=?", (current_session_id,)).fetchone())
            reps = rows_to_list(conn.execute("SELECT * FROM rep_record WHERE session_id=? ORDER BY rep_index", (current_session_id,)).fetchall())
        if not session:
            session = row_to_dict(conn.execute("SELECT * FROM workout_session ORDER BY created_at DESC LIMIT 1").fetchone()) or {}
            if session:
                reps = rows_to_list(conn.execute("SELECT * FROM rep_record WHERE session_id=? ORDER BY rep_index", (session["session_id"],)).fetchall())
    return {
        "profile": profile,
        "current_session_id": current_session_id,
        "latest_session": session or {},
        "rep_records": reps[-20:],
        "live_state": live_state,
    }


def reset_runtime_state() -> None:
    global current_session_id, live_state, live_seq, demo_mode_active
    current_session_id = None
    live_seq = 0
    runtime_devices.clear()
    demo_mode_active = False
    live_state = default_live_state()


def next_live_seq() -> int:
    """每收到一次 ESP32 实时状态，递增一次序号；网页可用它判断显示是否连续。"""
    global live_seq
    live_seq += 1
    return live_seq


# ------------------------- 生命周期 -------------------------

@app.on_event("startup")
async def on_startup() -> None:
    app.state.main_loop = asyncio.get_running_loop()
    init_db()
    # 服务器刚启动时不能把历史 last_seen 当成当前心跳。
    # 这里统一置离线，只有 ESP32 再次发心跳/实时数据后才显示在线。
    with get_conn() as conn:
        conn.execute("UPDATE device_status SET online=0, last_seen='' ")
        conn.commit()
    if DEMO_RESET_ON_START:
        clear_demo_data()
    reset_runtime_state()


# ------------------------- 基础接口 -------------------------

@app.get("/api/health")
def health() -> Dict[str, Any]:
    return {
        "ok": True,
        "time": now_iso(),
        "run_id": SERVER_RUN_ID,
        "current_session_id": current_session_id,
        "demo_reset_on_start": DEMO_RESET_ON_START,
        "version": "1.0.0",
    }


def system_status_payload() -> Dict[str, Any]:
    """给网页演示页用的轻量自检状态。

    这里不主动生成总结，也不主动生成语音，避免刷新页面时卡住后端。
    只检查配置、运行时连接、最近音频文件和缓存状态。
    """
    devices = read_devices()
    device_online = any(int(d.get("online") or 0) == 1 for d in devices)
    audio_files = sorted(AUDIO_DIR.glob("*.wav"), key=lambda x: x.stat().st_mtime if x.exists() else 0, reverse=True)
    latest_audio = audio_files[0].name if audio_files else ""
    ai_key = os.getenv("VOLCENGINE_API_KEY", "").strip()
    ai_configured = bool(ai_key and ai_key != "your_volcengine_api_key_here")
    return {
        "ok": True,
        "time": now_iso(),
        "version": "1.0.0",
        "run_id": SERVER_RUN_ID,
        "backend": {"ok": True, "text": "后端运行正常"},
        "websocket": {"ok": len(ws_manager.active) > 0, "clients": len(ws_manager.active)},
        "device": {"ok": device_online, "devices": devices},
        "ai": {"ok": ai_configured, "model": os.getenv("DEEPSEEK_MODEL", "ep-20260703110010-c5rbr")},
        "tts": {
            "ok": True,
            "engine": "Windows SAPI",
            "rate": os.getenv("SAPI_TTS_RATE", "2"),
            "latest_audio": latest_audio,
            "audio_count": len(audio_files),
        },
        "demo": {"active": demo_mode_active},
        "live": live_state,
        "current_session_id": current_session_id,
        "latest_voice_command": latest_voice_command,
    }


@app.get("/api/system/status")
def system_status() -> Dict[str, Any]:
    return system_status_payload()


@app.get("/api/audio/{filename}")
def get_audio(filename: str) -> FileResponse:
    # 只允许访问 audio_cache 下的 wav，避免路径穿越。
    safe = Path(filename).name
    if not safe.lower().endswith(".wav"):
        raise HTTPException(status_code=400, detail="only wav is supported")
    path = AUDIO_DIR / safe
    if not path.exists():
        raise HTTPException(status_code=404, detail="audio not found")
    return FileResponse(path, media_type="audio/wav", filename=safe)

@app.get("/api/demo/status")
def demo_status() -> Dict[str, Any]:
    payload = system_status_payload()
    payload.update({
        "demo_reset_on_start": DEMO_RESET_ON_START,
        "ws_clients": len(ws_manager.active),
    })
    return payload


@app.post("/api/demo/reset")
def demo_reset() -> Dict[str, Any]:
    clear_demo_data()
    reset_runtime_state()
    payload = {"ok": True, "message": "本次演示数据已清空", "run_id": SERVER_RUN_ID, "live": live_state}
    push_ws("reset", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id})
    return payload


# ------------------------- 设备接口 -------------------------

@app.post("/api/device/heartbeat")
def device_heartbeat(data: HeartbeatIn, request: Request) -> Dict[str, Any]:
    ip = data.ip or (request.client.host if request.client else "")
    touch_device(data.device_id, data.device_name, data.battery, data.firmware_version, ip)
    devices = read_devices()
    payload = {"ok": True, "device_id": data.device_id, "last_seen": now_iso(), "current_session_id": current_session_id}
    push_ws("device", {"devices": devices, "current_session_id": current_session_id})
    return payload


@app.get("/api/device/status")
def device_status() -> Dict[str, Any]:
    return {"devices": read_devices(), "current_session_id": current_session_id}


@app.websocket("/ws/live")
async def websocket_live(websocket: WebSocket) -> None:
    await ws_manager.connect(websocket)
    try:
        await websocket.send_json({
            "event": "snapshot",
            "time": now_iso(),
            "run_id": SERVER_RUN_ID,
            "live": live_state,
            "devices": read_devices(),
            "current_session_id": current_session_id,
            "latest_voice_command": latest_voice_command,
        })
        while True:
            # 前端会定时发送 ping；即使不发送，后端推送也不会被阻塞。
            await websocket.receive_text()
    except WebSocketDisconnect:
        pass
    except Exception:
        pass
    finally:
        await ws_manager.disconnect(websocket)


# ------------------------- 用户画像接口 -------------------------

@app.get("/api/user/profile")
def get_profile() -> Dict[str, Any]:
    with get_conn() as conn:
        row = conn.execute("SELECT * FROM user_profile WHERE id=1").fetchone()
    return {"profile": row_to_dict(row)}


@app.post("/api/user/profile")
def save_profile(data: ProfileIn) -> Dict[str, Any]:
    with get_conn() as conn:
        conn.execute(
            """
            INSERT INTO user_profile(id, name, height, weight, age, goal, level, dumbbell_weight, updated_at)
            VALUES (1, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(id) DO UPDATE SET
                name=excluded.name,
                height=excluded.height,
                weight=excluded.weight,
                age=excluded.age,
                goal=excluded.goal,
                level=excluded.level,
                dumbbell_weight=excluded.dumbbell_weight,
                updated_at=excluded.updated_at
            """,
            (data.name, data.height, data.weight, data.age, data.goal, data.level, data.dumbbell_weight, now_iso()),
        )
        conn.commit()
    return {"ok": True, "profile": data.model_dump()}


# ------------------------- 训练接口：ESP32 主要调用这些 -------------------------

@app.post("/api/workout/start")
def workout_start(data: WorkoutStartIn) -> Dict[str, Any]:
    session_id = new_session_id("S")
    set_current_session(session_id)
    live_state.update({
        "seq": live_seq,
        "device_id": data.device_id,
        "session_id": session_id,
        "exercise": data.exercise,
        "rep_count": 0,
        "valid_count": 0,
        "current_angle": 0,
        "speed_state": "normal",
        "range_state": "normal",
        "stability_score": 100,
        "current_error": "none",
        "status": "training",
        "run_mode": "online",
        "mode_text": "在线云端模式",
        "updated_at": now_iso(),
    })
    touch_device(data.device_id)
    payload = {"ok": True, "session_id": session_id, "start_time": now_iso(), "run_id": SERVER_RUN_ID}
    push_ws("live", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id})
    return payload


@app.post("/api/workout/live")
def update_live(data: LiveStateIn) -> Dict[str, Any]:
    # 如果 ESP32 没传 session_id，就自动归到 current_session_id。
    # 如果 current_session_id 也没有，就自动创建一次本轮训练，避免数据没有归属。
    sid = data.session_id or current_session_id
    if not sid:
        sid = new_session_id("AUTO")
        set_current_session(sid)
    else:
        set_current_session(sid)

    live_state.update(data.model_dump())
    live_state["session_id"] = sid
    live_state["run_id"] = SERVER_RUN_ID
    live_state["seq"] = next_live_seq()
    live_state["updated_at"] = now_iso()
    touch_device(data.device_id)
    push_ws("live", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id})
    return {"ok": True, "live": live_state, "current_session_id": current_session_id}


@app.get("/api/workout/live")
def get_live() -> Dict[str, Any]:
    return {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id, "latest_voice_command": latest_voice_command}


@app.post("/api/workout/rep")
def save_rep(data: RepRecordIn) -> Dict[str, Any]:
    sid = data.session_id or current_session_id
    if not sid:
        raise HTTPException(status_code=400, detail="没有训练 session_id，请先调用 /api/workout/start")
    set_current_session(sid)
    with get_conn() as conn:
        conn.execute(
            """
            INSERT INTO rep_record(session_id, rep_index, duration, up_time, down_time, max_angle, min_angle,
                                   range_score, speed_score, stability_score, error_type, created_at)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                sid, data.rep_index, data.duration, data.up_time, data.down_time,
                data.max_angle, data.min_angle, data.range_score, data.speed_score,
                data.stability_score, data.error_type, now_iso()
            ),
        )
        conn.commit()
    push_ws("rep", {"session_id": sid, "rep": data.model_dump(), "live": live_state, "current_session_id": current_session_id})
    return {"ok": True, "session_id": sid}



def sanitize_audio_name(session_id: str) -> str:
    return "".join(ch if ch.isalnum() or ch in {"_", "-"} else "_" for ch in session_id)[:80] or "latest"


def build_training_voice_text(session: Dict[str, Any], ai_summary: str) -> str:
    """给 ESP32 喇叭播放用的总结文本。

    用户的演示视频总时长控制在 3 分钟以内，所以 训练语音总结不能太长。
    网页显示和 ESP32 喇叭播放使用同一段简洁总结，默认控制在 180 个汉字以内。
    """
    max_chars = int(os.getenv("TRAINING_VOICE_MAX_CHARS", "180"))
    cleaned = clean_text_for_speech(ai_summary or "", max_chars=max_chars)
    if cleaned and not cleaned.startswith("训练总结生成失败"):
        return cleaned

    total = int(session.get("total_reps") or 0)
    valid = int(session.get("valid_reps") or 0)
    score = float(session.get("overall_score") or 0)
    main_problem = str(session.get("main_problem") or "整体动作较稳定")
    fallback = (
        f"本组训练完成，共完成{total}次，有效{valid}次，综合评分{score:.0f}分。"
        f"主要问题是{main_problem}。下一组建议控制下放速度，保持动作稳定，保证完整幅度。"
    )
    return clean_text_for_speech(fallback, max_chars=max_chars)


def make_training_summary_audio(session: Dict[str, Any], ai_summary: str) -> Dict[str, Any]:
    """生成 ESP32 可直接下载播放的 16kHz/16bit/mono WAV。失败时返回错误，不影响网页总结。"""
    sid = str(session.get("session_id") or "latest")
    voice_text = build_training_voice_text(session, ai_summary)
    filename = f"summary_{sanitize_audio_name(sid)}.wav"
    wav_path = AUDIO_DIR / filename
    try:
        generate_wav_with_windows_sapi(voice_text, wav_path)
        return {
            "ai_voice_text": voice_text,
            "ai_audio_url": f"/api/audio/{filename}",
            "ai_audio_ready": True,
            "ai_audio_error": "",
        }
    except Exception as exc:
        return {
            "ai_voice_text": voice_text,
            "ai_audio_url": "",
            "ai_audio_ready": False,
            "ai_audio_error": str(exc),
        }


def save_session_and_ai(data: WorkoutFinishIn) -> Dict[str, Any]:
    sid = data.session_id or current_session_id
    if not sid:
        sid = new_session_id("FINISH")
    set_current_session(sid)

    session = data.model_dump()
    session["session_id"] = sid
    session["start_time"] = session.get("start_time") or now_iso()
    session["end_time"] = session.get("end_time") or now_iso()
    session["created_at"] = now_iso()
    ai_summary = ""
    prompt = ""

    with get_conn() as conn:
        profile = row_to_dict(conn.execute("SELECT * FROM user_profile WHERE id=1").fetchone()) or {}

    if data.generate_ai:
        prompt = build_workout_prompt(profile, session)
        try:
            ai_summary = call_deepseek([
                {"role": "system", "content": "你是一名专业健身私教。只分析本次智能哑铃训练会话，不要引用不存在的历史用户数据。"},
                {"role": "user", "content": prompt},
            ])
        except Exception as exc:
            ai_summary = f"训练总结生成失败：{exc}"

    session["ai_summary"] = ai_summary
    audio_result = make_training_summary_audio(session, ai_summary) if data.generate_ai else {"ai_voice_text": "", "ai_audio_url": "", "ai_audio_ready": False, "ai_audio_error": ""}
    session.update(audio_result)

    with get_conn() as conn:
        conn.execute(
            """
            INSERT INTO workout_session(session_id, device_id, exercise, start_time, end_time, total_reps, valid_reps,
                                        overall_score, range_score, speed_score, stability_score, avg_up_time, avg_down_time,
                                        error_range_not_enough, error_down_too_fast, error_shake_too_much, main_problem,
                                        ai_summary, created_at)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(session_id) DO UPDATE SET
                end_time=excluded.end_time,
                total_reps=excluded.total_reps,
                valid_reps=excluded.valid_reps,
                overall_score=excluded.overall_score,
                range_score=excluded.range_score,
                speed_score=excluded.speed_score,
                stability_score=excluded.stability_score,
                avg_up_time=excluded.avg_up_time,
                avg_down_time=excluded.avg_down_time,
                error_range_not_enough=excluded.error_range_not_enough,
                error_down_too_fast=excluded.error_down_too_fast,
                error_shake_too_much=excluded.error_shake_too_much,
                main_problem=excluded.main_problem,
                ai_summary=excluded.ai_summary,
                created_at=excluded.created_at
            """,
            (
                session["session_id"], session["device_id"], session["exercise"], session["start_time"], session["end_time"],
                session["total_reps"], session["valid_reps"], session["overall_score"], session["range_score"], session["speed_score"],
                session["stability_score"], session["avg_up_time"], session["avg_down_time"], session["error_range_not_enough"],
                session["error_down_too_fast"], session["error_shake_too_much"], session["main_problem"], ai_summary, session["created_at"]
            ),
        )
        if data.generate_ai:
            conn.execute(
                "INSERT INTO ai_feedback(session_id, prompt, reply, created_at) VALUES (?, ?, ?, ?)",
                (session["session_id"], prompt, ai_summary, now_iso()),
            )
        conn.commit()
    return {"ok": True, "session": session, "ai_summary": ai_summary, "ai_voice_text": session.get("ai_voice_text", ""), "ai_audio_url": session.get("ai_audio_url", ""), "ai_audio_ready": session.get("ai_audio_ready", False), "ai_audio_error": session.get("ai_audio_error", ""), "current_session_id": current_session_id}


@app.post("/api/workout/finish")
def workout_finish(data: WorkoutFinishIn) -> Dict[str, Any]:
    result = save_session_and_ai(data)
    live_state["status"] = "finished"
    live_state["updated_at"] = now_iso()
    push_ws("finish", {"live": live_state, "session": result.get("session"), "devices": read_devices(), "current_session_id": current_session_id})
    return result


@app.get("/api/workout/current")
def workout_current() -> Dict[str, Any]:
    session = get_latest_finished_session()
    reps = []
    if session:
        with get_conn() as conn:
            reps = rows_to_list(conn.execute("SELECT * FROM rep_record WHERE session_id=? ORDER BY rep_index", (session["session_id"],)).fetchall())
    return {"current_session_id": current_session_id, "session": session, "reps": reps, "live": live_state}


@app.get("/api/workout/history")
def workout_history(limit: int = 20) -> Dict[str, Any]:
    with get_conn() as conn:
        rows = conn.execute(
            "SELECT * FROM workout_session ORDER BY created_at DESC LIMIT ?",
            (limit,),
        ).fetchall()
    return {"items": rows_to_list(rows), "current_session_id": current_session_id, "run_id": SERVER_RUN_ID}


@app.get("/api/workout/session/{session_id}")
def workout_detail(session_id: str) -> Dict[str, Any]:
    with get_conn() as conn:
        session = row_to_dict(conn.execute("SELECT * FROM workout_session WHERE session_id=?", (session_id,)).fetchone())
        if not session:
            raise HTTPException(status_code=404, detail="session not found")
        reps = rows_to_list(conn.execute("SELECT * FROM rep_record WHERE session_id=? ORDER BY rep_index", (session_id,)).fetchall())
        ai = rows_to_list(conn.execute("SELECT * FROM ai_feedback WHERE session_id=? ORDER BY created_at DESC", (session_id,)).fetchall())
    return {"session": session, "reps": reps, "ai_feedback": ai, "current_session_id": current_session_id}


@app.get("/api/workout/trend")
def workout_trend(limit: int = 12) -> Dict[str, Any]:
    with get_conn() as conn:
        rows = conn.execute(
            """
            SELECT session_id, created_at, exercise, total_reps, valid_reps, overall_score, range_score, speed_score,
                   stability_score, error_range_not_enough, error_down_too_fast, error_shake_too_much
            FROM workout_session ORDER BY created_at DESC LIMIT ?
            """,
            (limit,),
        ).fetchall()
    items = list(reversed(rows_to_list(rows)))
    if items:
        with get_conn() as conn:
            for item in items:
                sid = item.get("session_id")
                rep_errors = rows_to_list(conn.execute(
                    "SELECT error_type, COUNT(*) AS c FROM rep_record WHERE session_id=? GROUP BY error_type",
                    (sid,),
                ).fetchall())
                counts = {str(r.get("error_type")): int(r.get("c") or 0) for r in rep_errors}
                item["error_side_warn"] = counts.get("side_warn", 0)
                item["error_side_too_much"] = counts.get("side_too_much", 0)
    return {"items": items, "current_session_id": current_session_id, "run_id": SERVER_RUN_ID}



# ------------------------- ESP32 麦克风语音指令接口 -------------------------

VOICE_CONFIG_PATH = ROOT_DIR / "voice_config.json"
DEFAULT_WAKE_WORD = os.getenv("VOICE_WAKE_WORD", "智能哑铃").strip() or "智能哑铃"
DEFAULT_WAKE_ALIASES = [
    # 标准唤醒词
    "智能哑铃", "智 能 哑 铃",
    # “哑铃”常被 Windows SAPI 识别成亚铃/雅铃/牙铃/哑林/亚林/亚民/牙民等
    "智能亚铃", "智能雅铃", "智能牙铃", "智能哑林", "智能亚林",
    "智能亚民", "智能哑民", "智能牙民", "智能雅民", "智能亚明", "智能亚名",
    "只能哑铃", "只能亚民", "只能亚铃",
    # 现场测试中常见误识别：是南亚名、是门牙、诗人嫩芽民等
    "是南亚名", "南亚名", "是门牙", "门牙", "诗人嫩芽民", "嫩芽民",
    "智能亚名", "智能亚明", "只能亚民", "智能芽民", "智能牙名", "智能牙明",
    # 可作为备用的自然称呼
    "智能教练", "哑铃教练",
]
VOICE_EXERCISES = [
    # 加入短指令和常见近音误识别，方便说“智能哑铃，弯举/侧举/前平举”。
    {"key": "curl", "name": "哑铃弯举", "action": "select_curl", "phrases": ["哑铃弯举", "弯举", "腕举", "完举", "玩具", "碗举", "二头弯举", "二头肌"]},
    {"key": "lateral_raise", "name": "侧平举", "action": "select_lateral_raise", "phrases": ["侧平举", "侧平局", "测评局", "测评举", "侧举", "肩部侧平举"]},
    {"key": "front_raise", "name": "前平举", "action": "select_front_raise", "phrases": ["前平举", "前平局", "前凭举", "前举", "前抬", "前抬举", "肩前平举"]},
]
VOICE_INPUT_DIR = AUDIO_DIR / "voice_inputs"
VOICE_INPUT_DIR.mkdir(parents=True, exist_ok=True)


@app.get("/api/audio/voice_inputs/{filename}")
def get_voice_input_audio(filename: str) -> FileResponse:
    safe = Path(filename).name
    if not safe.lower().endswith(".wav"):
        raise HTTPException(status_code=400, detail="only wav is supported")
    path = VOICE_INPUT_DIR / safe
    if not path.exists():
        raise HTTPException(status_code=404, detail="voice input audio not found")
    return FileResponse(path, media_type="audio/wav", filename=safe)


def load_voice_config() -> Dict[str, Any]:
    data = {"wake_word": DEFAULT_WAKE_WORD}
    try:
        if VOICE_CONFIG_PATH.exists():
            saved = json.loads(VOICE_CONFIG_PATH.read_text(encoding="utf-8"))
            if isinstance(saved, dict):
                data.update(saved)
    except Exception:
        pass
    wake_word = str(data.get("wake_word") or DEFAULT_WAKE_WORD).strip() or DEFAULT_WAKE_WORD
    data["wake_word"] = wake_word
    data["aliases"] = build_wake_aliases(wake_word)
    return data


def save_voice_config(data: Dict[str, Any]) -> Dict[str, Any]:
    wake_word = str(data.get("wake_word") or DEFAULT_WAKE_WORD).strip() or DEFAULT_WAKE_WORD
    # 只保存主唤醒词，别名由后端自动补齐，防止网页乱填导致识别变窄。
    VOICE_CONFIG_PATH.write_text(json.dumps({"wake_word": wake_word}, ensure_ascii=False, indent=2), encoding="utf-8")
    return load_voice_config()


def build_wake_aliases(wake_word: str) -> list[str]:
    base = [wake_word, *DEFAULT_WAKE_ALIASES]
    # 针对“智能哑铃”这类中文 STT 常见同音误识别，整理更宽松的别名。
    if "智能" in wake_word or "哑铃" in wake_word:
        base += [
            wake_word.replace("哑铃", "亚铃"),
            wake_word.replace("哑铃", "雅铃"),
            wake_word.replace("哑铃", "牙铃"),
            wake_word.replace("智能", "只能"),
            wake_word.replace("智能", "智 能"),
        ]
    out: list[str] = []
    seen = set()
    for w in base:
        nw = normalize_command_text(w) if "normalize_command_text" in globals() else re.sub(r"[\s,，。！？!?.、:：;；\"'“”‘’（）()\[\]{}<>《》]+", "", str(w))
        if nw and nw not in seen:
            seen.add(nw)
            out.append(str(w))
    return out


def repair_chinese_mojibake(text: str) -> str:
    """修复 Windows PowerShell / Python 编码不一致导致的中文乱码。

    典型现象：智能哑铃 被返回成 鏅鸿兘鍝戦搩。
    这是 UTF-8 字节被 GBK/CP936 错误解码后的结果。
    """
    text = (text or "").strip()
    if not text:
        return ""

    candidates = [text]
    for enc in ("gbk", "cp936"):
        try:
            fixed = text.encode(enc, errors="strict").decode("utf-8", errors="strict")
            if fixed and fixed not in candidates:
                candidates.append(fixed)
        except Exception:
            pass

    # 优先选择包含中文指令关键词的版本。
    keywords = [
        "智能", "哑铃", "亚铃", "雅铃", "教练", "弯举", "侧平举", "前平举", "前举",
        "训练", "结束", "开始", "重新", "音量", "多少次", "动作",
    ]
    for c in candidates:
        if any(k in c for k in keywords):
            return c
    return candidates[-1]


def normalize_command_text(text: str) -> str:
    text = repair_chinese_mojibake(text)
    # 去掉常见空格和标点，让“智能哑铃，结束训练”“智能哑铃结束训练”都能命中。
    return re.sub(r"[\s,，。！？!?.、:：;；\"'“”‘’（）()\[\]{}<>《》]+", "", text)


def get_all_wake_candidates() -> list[str]:
    """返回更宽松的唤醒词候选。

    现场测试发现 Windows SAPI 会把“智能哑铃”识别成“智能亚民”“是南亚名”
    “是门牙”“诗人嫩芽民”等，所以这里不要只依赖完全相同的文字。
    """
    cfg = load_voice_config()
    items = [cfg.get("wake_word") or DEFAULT_WAKE_WORD]
    items += list(cfg.get("aliases") or [])
    items += DEFAULT_WAKE_ALIASES
    # 根据网页设置的主唤醒词自动补一组近音词。
    main_wake = str(cfg.get("wake_word") or DEFAULT_WAKE_WORD)
    for a, bs in {
        "哑铃": ["亚铃", "雅铃", "牙铃", "哑林", "亚林", "亚民", "哑民", "牙民", "亚明", "亚名"],
        "智能": ["只能", "是能", "诗能", "知能", "智能"],
    }.items():
        if a in main_wake:
            for b in bs:
                items.append(main_wake.replace(a, b))
    out: list[str] = []
    seen = set()
    for x in items:
        x = str(x or "").strip()
        nx = normalize_command_text(x)
        if nx and nx not in seen:
            seen.add(nx)
            out.append(x)
    return out


def match_wake_word(norm: str) -> tuple[str, str]:
    """返回 (wake_word, command_after_wake)。找不到返回 ("", norm)。"""
    for w in sorted(get_all_wake_candidates(), key=lambda x: len(normalize_command_text(str(x))), reverse=True):
        nw = normalize_command_text(str(w))
        if not nw:
            continue
        idx = norm.find(nw)
        if idx >= 0:
            return str(w), norm[idx + len(nw):]

    # 进一步兜底：有些识别会只留下“南亚名/门牙/嫩芽民/亚民”等核心近音片段。
    fuzzy_parts = [
        "智能亚民", "智能哑民", "智能亚名", "智能亚明",
        "是南亚名", "南亚名", "是门牙", "门牙", "诗人嫩芽民", "嫩芽民",
    "智能亚名", "智能亚明", "只能亚民", "智能芽民", "智能牙名", "智能牙明",
        "亚民", "哑民", "牙民", "亚名", "亚明",
    ]
    for part in sorted(fuzzy_parts, key=len, reverse=True):
        npart = normalize_command_text(part)
        idx = norm.find(npart)
        if idx >= 0:
            return part, norm[idx + len(npart):]
    return "", norm



def build_stt_command_phrases(followup: bool = False) -> list[str]:
    """给 Windows SAPI 一个小词表，比纯 Dictation 更适合比赛口令识别。

    followup=False：第一句话通常带唤醒词，词表包含“智能哑铃 + 指令”和单独唤醒词。
    followup=True：已经唤醒后，第二句话可以只说“弯举/结束/次数”，词表优先加入裸指令。
    """
    wakes = get_all_wake_candidates()
    commands = [
        "哑铃弯举", "弯举", "腕举", "完举", "玩具", "侧平举", "侧平局", "侧举", "前平举", "前平局", "前举",
        "开始", "开始训练", "结束", "结束训练", "停止", "停止训练", "重新开始",
        "下一组", "音量加", "音量家", "音量嘉", "音量大", "加音量", "声音大", "声音加", "声音加大", "大一点", "大点", "调大", "调高",
        "音量减", "音量剪", "音量见", "音量键", "音量小", "减音量", "声音小", "声音减", "小一点", "小点", "调小", "调低",
        "次数", "多少次",
        "我做了多少次", "我的动作怎么样", "当前状态", "训练项目", "做什么训练",
    ]
    phrases: list[str] = []
    if followup:
        # 二段式唤醒后的指令阶段：优先识别短指令，不要求再说唤醒词。
        phrases += commands
    for w in wakes:
        w = str(w).strip()
        if not w:
            continue
        # 加入单独唤醒词，保证用户只说“智能哑铃”时能得到“我在”。
        phrases.append(w)
        for c in commands:
            phrases.append(f"{w} {c}")
            phrases.append(f"{w}{c}")
    out: list[str] = []
    seen = set()
    for x in phrases:
        nx = normalize_command_text(x)
        if nx and nx not in seen:
            seen.add(nx)
            out.append(x)
    return out[:200]

def transcribe_wav_with_windows_sapi(wav_path: Path, followup: bool = False) -> Dict[str, Any]:
    """使用 Windows 自带 System.Speech 对 16k/16bit 单声道 WAV 做离线识别。"""
    mock = os.getenv("VOICE_STT_MOCK_TEXT", "").strip()
    if mock:
        return {"ok": True, "text": mock, "engine": "mock", "error": ""}

    mode = os.getenv("VOICE_STT_MODE", "windows_sapi").strip().lower()
    if mode not in {"windows_sapi", "sapi", "windows"}:
        return {"ok": False, "text": "", "engine": mode, "error": f"Unsupported VOICE_STT_MODE={mode}"}

    safe_path = str(wav_path.resolve()).replace("'", "''")
    phrases = build_stt_command_phrases(followup=followup)
    ps_phrases = "@(" + ",".join("'" + p.replace("'", "''") + "'" for p in phrases) + ")"
    ps = f"""
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8
Add-Type -AssemblyName System.Speech
$wavPath = '{safe_path}'
$phrases = {ps_phrases}
try {{
  $culture = [System.Globalization.CultureInfo]::GetCultureInfo('zh-CN')
  $rec = New-Object System.Speech.Recognition.SpeechRecognitionEngine($culture)
}} catch {{
  $rec = New-Object System.Speech.Recognition.SpeechRecognitionEngine
}}
try {{
  $choices = New-Object System.Speech.Recognition.Choices
  $choices.Add([string[]]$phrases) | Out-Null
  $gb = New-Object System.Speech.Recognition.GrammarBuilder
  try {{ $gb.Culture = [System.Globalization.CultureInfo]::GetCultureInfo('zh-CN') }} catch {{}}
  $gb.Append($choices)
  $gram = New-Object System.Speech.Recognition.Grammar($gb)
  $rec.LoadGrammar($gram)
}} catch {{}}
try {{
  $rec.LoadGrammar((New-Object System.Speech.Recognition.DictationGrammar))
}} catch {{}}
$rec.SetInputToWaveFile($wavPath)
$result = $rec.Recognize([TimeSpan]::FromSeconds(10))
if ($result -ne $null) {{
  Write-Output $result.Text
}} else {{
  Write-Output ''
}}
$rec.Dispose()
""".strip()
    try:
        cp = subprocess.run(
            ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=20,
        )
    except Exception as exc:
        return {"ok": False, "text": "", "engine": "windows_sapi", "error": str(exc)}

    text = (cp.stdout or "").strip().splitlines()
    recognized_raw = text[-1].strip() if text else ""
    recognized = repair_chinese_mojibake(recognized_raw)
    if cp.returncode != 0:
        return {"ok": False, "text": recognized, "engine": "windows_sapi", "error": repair_chinese_mojibake((cp.stderr or "").strip())}
    return {"ok": bool(recognized), "text": recognized, "engine": "windows_sapi", "error": "" if recognized else "未识别到文字"}


def build_status_reply() -> str:
    reps = int(live_state.get("rep_count") or 0)
    valid = int(live_state.get("valid_count") or 0)
    status = str(live_state.get("status") or "waiting")
    err = str(live_state.get("current_error") or "none")
    score = float(live_state.get("stability_score") or 0)
    if status == "finished":
        return f"本组训练已结束，共完成{reps}次，有效{valid}次。"
    if err not in {"none", "normal", "finished", ""}:
        err_text = {
            "range_not_enough": "动作幅度不足",
            "down_too_fast": "下放过快",
            "shake_too_much": "动作不够稳定",
            "side_warn": "左右偏移偏大",
            "side_too_much": "左右偏移过大",
        }.get(err, err)
        return f"当前完成{reps}次，有效{valid}次。刚才主要问题是{err_text}。"
    return f"当前完成{reps}次，有效{valid}次，稳定性评分约{score:.0f}分，请继续保持。"


def parse_voice_command(text: str, allow_no_wake: bool = False) -> Dict[str, Any]:
    norm = normalize_command_text(text)
    wake = ""
    cmd = norm
    # 优先匹配更长的唤醒词，并加入常见近音误识别兜底。
    wake, cmd = match_wake_word(norm)

    if not wake and allow_no_wake and norm:
        # “智能哑铃 → 我在”后的跟随指令阶段：允许第二句话不带唤醒词。
        wake = "followup"
        cmd = norm

    if not wake:
        # 没有识别到唤醒词时只记录结果，不触发设备语音反馈。
        return {
            "wake_ok": False,
            "wake_word": "",
            "action": "ignored_no_wake",
            "reply": "",
            "should_reply": False,
        }

    if not cmd:
        # 唤醒成功后的“我在，请说指令”改由 ESP32 本地播放，避免等待后端 TTS 造成二段式指令被静音窗口挡住。
        return {"wake_ok": True, "wake_word": wake, "action": "wake_only", "reply": "我在，请说指令。", "should_reply": True}

    if any(k in cmd for k in ["有哪些训练", "什么锻炼", "什么训练", "训练项目", "做什么"]):
        return {"wake_ok": True, "wake_word": wake, "action": "list_exercises", "reply": "可以选择哑铃弯举、侧平举或前平举。请说智能哑铃，哑铃弯举。", "should_reply": True}

    for ex in VOICE_EXERCISES:
        if any(k in cmd for k in ex["phrases"]):
            return {"wake_ok": True, "wake_word": wake, "action": ex["action"], "reply": f"已选择{ex['name']}。请保持起始姿态，开始校准。", "should_reply": True}

    if any(k in cmd for k in ["结束训练", "结束本组", "停止训练", "训练结束", "结束", "停止", "停下"]):
        return {"wake_ok": True, "wake_word": wake, "action": "finish_workout", "reply": "已结束训练。", "should_reply": False}

    if any(k in cmd for k in ["重新开始", "再来一组", "下一组", "重开", "重新训练", "再来"]):
        return {"wake_ok": True, "wake_word": wake, "action": "restart_workout", "reply": "好的，已开始下一组训练。", "should_reply": True}

    if any(k in cmd for k in ["开始训练", "开始", "启动训练"]):
        return {"wake_ok": True, "wake_word": wake, "action": "start_training", "reply": "好的，开始训练。", "should_reply": True}

    if any(k in cmd for k in ["音量加", "音量家", "音量嘉", "音量夹", "音量大", "加音量", "声音大", "声音加", "声音加大", "大声一点", "大一点", "大点", "调大", "调高", "高一点"]):
        return {"wake_ok": True, "wake_word": wake, "action": "volume_up", "reply": "音量加。", "should_reply": False}

    if any(k in cmd for k in ["音量减", "音量剪", "音量见", "音量键", "音量件", "音量小", "减音量", "声音小", "声音减", "小声一点", "小一点", "小点", "调小", "调低", "低一点"]):
        return {"wake_ok": True, "wake_word": wake, "action": "volume_down", "reply": "音量减。", "should_reply": False}

    if any(k in cmd for k in ["多少次", "做了几次", "练了几次", "当前状态", "动作怎么样", "练得怎么样", "怎么样", "次数"]):
        return {"wake_ok": True, "wake_word": wake, "action": "report_status", "reply": build_status_reply(), "should_reply": True}

    return {
        "wake_ok": True,
        "wake_word": wake,
        "action": "unknown_command",
        "reply": "我听到了唤醒词，但没有识别到明确指令。可以说哑铃弯举、侧平举、前平举、结束训练、重新开始、音量加，或者我做了多少次。",
        "should_reply": True,
    }


def make_command_reply_audio(reply: str) -> Dict[str, Any]:
    clean = clean_text_for_speech(reply or "", max_chars=80)
    if not clean:
        return {"audio_url": "", "audio_ready": False, "audio_error": "empty reply"}
    filename = f"cmd_{datetime.now().strftime('%Y%m%d%H%M%S')}_{uuid4().hex[:6]}.wav"
    wav_path = AUDIO_DIR / filename
    try:
        generate_wav_with_windows_sapi(clean, wav_path)
        return {"audio_url": f"/api/audio/{filename}", "audio_ready": True, "audio_error": ""}
    except Exception as exc:
        return {"audio_url": "", "audio_ready": False, "audio_error": str(exc)}


@app.post("/api/voice/command_wav")
async def voice_command_wav(request: Request) -> Dict[str, Any]:
    global latest_voice_command
    audio = await request.body()
    followup = str(request.headers.get("X-Voice-Followup", "0")).lower() in {"1", "true", "yes", "on"}
    if not audio or len(audio) < 1000:
        raise HTTPException(status_code=400, detail="empty audio")
    if len(audio) > 400_000:
        raise HTTPException(status_code=413, detail="audio too large")

    device_id = request.headers.get("X-Device-Id", "dumbbell_001")
    filename = f"voice_{datetime.now().strftime('%Y%m%d%H%M%S')}_{uuid4().hex[:6]}.wav"
    wav_path = VOICE_INPUT_DIR / filename
    wav_path.write_bytes(audio)

    stt = transcribe_wav_with_windows_sapi(wav_path, followup=followup)
    stt["text"] = repair_chinese_mojibake(stt.get("text", ""))
    parsed = parse_voice_command(stt.get("text", ""), allow_no_wake=followup)

    # 调试关键：无论有没有唤醒词，都把识别结果打印到后端窗口。
    # 这样可以先判断是“没识别出文字”，还是“识别出了文字但唤醒词/指令没命中”。
    print(
        f"[VOICE STT] file={filename} device={device_id} "
        f"engine={stt.get('engine', '')} ok={bool(stt.get('ok'))} "
        f"text={stt.get('text', '')!r} norm={normalize_command_text(stt.get('text', ''))!r} followup={followup} "
        f"error={stt.get('error', '')!r} wake_ok={bool(parsed.get('wake_ok', False))} "
        f"wake={parsed.get('wake_word', '')!r} action={parsed.get('action', 'none')}",
        flush=True,
    )

    if parsed.get("should_reply", parsed.get("wake_ok", False)) and parsed.get("reply"):
        audio_result = make_command_reply_audio(parsed["reply"])
    else:
        audio_result = {"audio_url": "", "audio_ready": False, "audio_error": "no reply requested"}

    latest_voice_command = {
        "device_id": device_id,
        "recognized_text": stt.get("text", ""),
        "normalized_text": normalize_command_text(stt.get("text", "")),
        "followup": followup,
        "stt_ok": bool(stt.get("ok")),
        "stt_engine": stt.get("engine", ""),
        "stt_error": stt.get("error", ""),
        "wake_ok": parsed.get("wake_ok", False),
        "wake_word": parsed.get("wake_word", ""),
        "action": parsed.get("action", "none"),
        "reply": parsed.get("reply", ""),
        "audio_url": audio_result.get("audio_url", ""),
        "audio_ready": audio_result.get("audio_ready", False),
        "audio_error": audio_result.get("audio_error", ""),
        "wav_file": filename,
        "wav_url": f"/api/audio/voice_inputs/{filename}",
        "wake_config": load_voice_config(),
        "updated_at": now_iso(),
    }

    push_ws("voice_command", {"latest_voice_command": latest_voice_command, "live": live_state, "current_session_id": current_session_id})
    return {"ok": True, **latest_voice_command, "live": live_state, "current_session_id": current_session_id}


@app.get("/api/voice/config")
def voice_config_get() -> Dict[str, Any]:
    return {"ok": True, "config": load_voice_config(), "exercises": VOICE_EXERCISES}


@app.post("/api/voice/config")
def voice_config_save(data: VoiceConfigIn) -> Dict[str, Any]:
    cfg = save_voice_config(data.model_dump())
    push_ws("voice_config", {"voice_config": cfg})
    return {"ok": True, "config": cfg, "exercises": VOICE_EXERCISES}


@app.get("/api/voice/latest")
def voice_latest() -> Dict[str, Any]:
    return {"ok": True, "latest_voice_command": latest_voice_command, "voice_config": load_voice_config()}

# ------------------------- 网页接口 -------------------------

@app.get("/api/dashboard")
def dashboard() -> Dict[str, Any]:
    with get_conn() as conn:
        sessions = rows_to_list(conn.execute("SELECT * FROM workout_session ORDER BY created_at DESC LIMIT 10").fetchall())
        total = conn.execute("SELECT COUNT(*) AS c, COALESCE(SUM(total_reps),0) AS reps FROM workout_session").fetchone()
        avg = conn.execute("SELECT COALESCE(AVG(overall_score),0) AS score FROM workout_session").fetchone()
        latest = None
        if current_session_id:
            latest = row_to_dict(conn.execute("SELECT * FROM workout_session WHERE session_id=?", (current_session_id,)).fetchone())
        if not latest:
            latest = sessions[0] if sessions else None
    # session 表只保存三类汇总错误；rep_record 里会保存左右偏移等单次动作错误。
    with get_conn() as conn:
        rep_error_rows = rows_to_list(conn.execute(
            "SELECT error_type, COUNT(*) AS c FROM rep_record WHERE error_type IS NOT NULL AND error_type != '' GROUP BY error_type"
        ).fetchall())
    rep_error_counts = {str(r.get("error_type")): int(r.get("c") or 0) for r in rep_error_rows}
    error_totals = {
        "range_not_enough": sum(int(s.get("error_range_not_enough") or 0) for s in sessions),
        "down_too_fast": sum(int(s.get("error_down_too_fast") or 0) for s in sessions),
        "shake_too_much": sum(int(s.get("error_shake_too_much") or 0) for s in sessions),
        "side_warn": rep_error_counts.get("side_warn", 0),
        "side_too_much": rep_error_counts.get("side_too_much", 0),
    }
    return {
        "run_id": SERVER_RUN_ID,
        "current_session_id": current_session_id,
        "total_sessions": int(total["c"]),
        "total_reps": int(total["reps"]),
        "avg_score": round(float(avg["score"]), 1),
        "latest": latest,
        "error_totals": error_totals,
        "live": live_state,
        "mode_text": "单设备单用户演示模式：默认只分析本次训练会话或最近完成训练。",
    }


@app.post("/api/ai/chat")
def ai_chat(data: ChatIn) -> Dict[str, Any]:
    ctx = get_current_context_for_ai()
    context = f"""
当前系统模式：单设备、单用户、单次训练会话演示模式。
要求：优先基于当前训练会话或最近一次完成训练回答；不要假设有长期历史画像；如果没有训练数据，就只回答通用健身建议。

用户画像：{ctx['profile']}
当前 session_id：{ctx['current_session_id']}
实时状态：{ctx['live_state']}
最近完成训练：{ctx['latest_session']}
最近单次动作记录：{ctx['rep_records']}
用户问题：{data.message}
""".strip()
    try:
        reply = call_deepseek([
            {"role": "system", "content": "你是智能哑铃系统中的 智能训练私教，请基于本次训练数据用简洁中文回答。"},
            {"role": "user", "content": context},
        ])
    except Exception as exc:
        reply = f"回复失败：{exc}"
    return {"reply": reply, "current_session_id": current_session_id}


# ------------------------- 演示数据接口 -------------------------

@app.post("/api/demo/start")
def demo_start() -> Dict[str, Any]:
    """网页演示模式：没有真实 ESP32 时，也能模拟在线设备和实时数据。"""
    global demo_mode_active
    demo_mode_active = True
    sid = current_session_id or new_session_id("DEMO_LIVE")
    set_current_session(sid)
    touch_device("dumbbell_001", "演示模拟设备", 100, "demo-1.0", "127.0.0.1")
    live_state.update({
        "run_id": SERVER_RUN_ID,
        "seq": next_live_seq(),
        "device_id": "dumbbell_001",
        "session_id": sid,
        "exercise": "哑铃弯举",
        "rep_count": 0,
        "valid_count": 0,
        "current_angle": 0,
        "speed_state": "normal",
        "range_state": "normal",
        "stability_score": 100,
        "current_error": "none",
        "status": "training",
        "run_mode": "demo",
        "mode_text": "网页演示模式",
        "updated_at": now_iso(),
    })
    push_ws("demo_start", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id, "system": system_status_payload()})
    return {"ok": True, "message": "演示模式已开启", "live": live_state, "current_session_id": current_session_id}


@app.post("/api/demo/stop")
def demo_stop() -> Dict[str, Any]:
    global demo_mode_active
    demo_mode_active = False
    live_state["status"] = "idle"
    live_state["updated_at"] = now_iso()
    push_ws("demo_stop", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id, "system": system_status_payload()})
    return {"ok": True, "message": "演示模式已停止", "live": live_state, "current_session_id": current_session_id}


@app.post("/api/demo/generate")
def demo_generate() -> Dict[str, Any]:
    global demo_mode_active
    demo_mode_active = True
    touch_device("dumbbell_001", "演示模拟设备", 100, "demo-1.0", "127.0.0.1")
    session_id = new_session_id("DEMO")
    set_current_session(session_id)
    total_reps = random.randint(10, 15)
    valid_reps = random.randint(max(1, total_reps - 4), total_reps)
    err_range = random.randint(0, 2)
    err_fast = random.randint(0, 3)
    err_shake = random.randint(0, 2)
    range_score = random.randint(76, 95)
    speed_score = random.randint(70, 92)
    stability_score = random.randint(72, 94)
    overall = round((range_score + speed_score + stability_score) / 3, 1)
    start = (datetime.now() - timedelta(minutes=2)).isoformat(timespec="seconds")
    finish = WorkoutFinishIn(
        device_id="dumbbell_001",
        session_id=session_id,
        exercise="哑铃弯举",
        start_time=start,
        end_time=now_iso(),
        total_reps=total_reps,
        valid_reps=valid_reps,
        overall_score=overall,
        range_score=range_score,
        speed_score=speed_score,
        stability_score=stability_score,
        avg_up_time=round(random.uniform(0.7, 1.1), 2),
        avg_down_time=round(random.uniform(1.0, 1.8), 2),
        error_range_not_enough=err_range,
        error_down_too_fast=err_fast,
        error_shake_too_much=err_shake,
        main_problem="后半组离心阶段控制不足" if err_fast >= err_range else "动作幅度略有不足",
        generate_ai=True,
    )
    for i in range(1, total_reps + 1):
        error = "none"
        if i > valid_reps:
            error = random.choice(["down_too_fast", "range_not_enough", "shake_too_much"])
        save_rep(RepRecordIn(
            session_id=session_id,
            rep_index=i,
            duration=round(random.uniform(1.4, 2.4), 2),
            up_time=round(random.uniform(0.6, 1.1), 2),
            down_time=round(random.uniform(0.8, 1.6), 2),
            max_angle=round(random.uniform(65, 88), 1),
            min_angle=round(random.uniform(5, 18), 1),
            range_score=random.randint(70, 96),
            speed_score=random.randint(68, 95),
            stability_score=random.randint(70, 96),
            error_type=error,
        ))
    result = save_session_and_ai(finish)
    live_state.update({
        "seq": next_live_seq(),
        "device_id": "dumbbell_001",
        "session_id": session_id,
        "exercise": "哑铃弯举",
        "rep_count": total_reps,
        "valid_count": valid_reps,
        "current_angle": 0,
        "speed_state": "finished",
        "range_state": "finished",
        "stability_score": stability_score,
        "current_error": "none",
        "status": "finished",
        "run_mode": live_state.get("run_mode", "online"),
        "mode_text": live_state.get("mode_text", "在线云端模式"),
        "updated_at": now_iso(),
    })
    push_ws("demo_session", {"live": live_state, "session": result.get("session"), "devices": read_devices(), "current_session_id": current_session_id, "system": system_status_payload()})
    return result


@app.post("/api/demo/live")
def demo_live() -> Dict[str, Any]:
    global demo_mode_active
    demo_mode_active = True
    touch_device("dumbbell_001", "演示模拟设备", 100, "demo-1.0", "127.0.0.1")
    sid = current_session_id
    if not sid:
        sid = new_session_id("LIVE")
        set_current_session(sid)
    rep = min(int(live_state.get("rep_count", 0)) + random.choice([0, 1]), 12)
    err = random.choice(["none", "none", "none", "down_too_fast", "range_not_enough", "shake_too_much"])
    live_state.update({
        "run_id": SERVER_RUN_ID,
        "seq": next_live_seq(),
        "device_id": "dumbbell_001",
        "session_id": sid,
        "exercise": "哑铃弯举",
        "rep_count": rep,
        "valid_count": rep if err == "none" else max(0, rep - 1),
        "current_angle": round(random.uniform(5, 85), 1),
        "speed_state": "fast" if err == "down_too_fast" else "normal",
        "range_state": "low" if err == "range_not_enough" else "normal",
        "stability_score": random.randint(68, 96),
        "current_error": err,
        "status": "training",
        "run_mode": "demo",
        "mode_text": "网页演示模式",
        "updated_at": now_iso(),
    })
    push_ws("live", {"live": live_state, "devices": read_devices(), "current_session_id": current_session_id, "system": system_status_payload()})
    return {"ok": True, "live": live_state, "current_session_id": current_session_id}


# ------------------------- 前端静态文件 -------------------------

app.mount("/assets", StaticFiles(directory=FRONTEND_DIR / "assets"), name="assets")


@app.get("/")
def index() -> FileResponse:
    return FileResponse(FRONTEND_DIR / "index.html")


@app.get("/{full_path:path}")
def spa_fallback(full_path: str) -> FileResponse:
    if full_path.startswith("api/"):
        raise HTTPException(status_code=404, detail="API not found")
    return FileResponse(FRONTEND_DIR / "index.html")
