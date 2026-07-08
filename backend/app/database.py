import sqlite3
from pathlib import Path
from datetime import datetime
from typing import Any, Dict, List, Optional

ROOT_DIR = Path(__file__).resolve().parents[2]
DATA_DIR = ROOT_DIR / "data"
DATA_DIR.mkdir(exist_ok=True)
DB_PATH = DATA_DIR / "smart_dumbbell.db"


def get_conn() -> sqlite3.Connection:
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    return conn


def now_iso() -> str:
    return datetime.now().isoformat(timespec="seconds")


def row_to_dict(row: sqlite3.Row | None) -> Optional[Dict[str, Any]]:
    return dict(row) if row else None


def rows_to_list(rows: List[sqlite3.Row]) -> List[Dict[str, Any]]:
    return [dict(r) for r in rows]


def init_db() -> None:
    with get_conn() as conn:
        cur = conn.cursor()
        cur.execute(
            """
            CREATE TABLE IF NOT EXISTS user_profile (
                id INTEGER PRIMARY KEY CHECK (id = 1),
                name TEXT DEFAULT '体验用户',
                height REAL DEFAULT 170,
                weight REAL DEFAULT 65,
                age INTEGER DEFAULT 20,
                goal TEXT DEFAULT '增肌塑形',
                level TEXT DEFAULT '新手',
                dumbbell_weight REAL DEFAULT 5,
                updated_at TEXT
            )
            """
        )
        cur.execute(
            """
            CREATE TABLE IF NOT EXISTS device_status (
                device_id TEXT PRIMARY KEY,
                device_name TEXT DEFAULT 'ESP32-S3 智能哑铃',
                online INTEGER DEFAULT 0,
                battery INTEGER DEFAULT 100,
                firmware_version TEXT DEFAULT 'v0.1.0',
                ip TEXT DEFAULT '',
                last_seen TEXT
            )
            """
        )
        cur.execute(
            """
            CREATE TABLE IF NOT EXISTS workout_session (
                session_id TEXT PRIMARY KEY,
                device_id TEXT,
                exercise TEXT,
                start_time TEXT,
                end_time TEXT,
                total_reps INTEGER DEFAULT 0,
                valid_reps INTEGER DEFAULT 0,
                overall_score REAL DEFAULT 0,
                range_score REAL DEFAULT 0,
                speed_score REAL DEFAULT 0,
                stability_score REAL DEFAULT 0,
                avg_up_time REAL DEFAULT 0,
                avg_down_time REAL DEFAULT 0,
                error_range_not_enough INTEGER DEFAULT 0,
                error_down_too_fast INTEGER DEFAULT 0,
                error_shake_too_much INTEGER DEFAULT 0,
                main_problem TEXT DEFAULT '',
                ai_summary TEXT DEFAULT '',
                created_at TEXT
            )
            """
        )
        cur.execute(
            """
            CREATE TABLE IF NOT EXISTS rep_record (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                session_id TEXT,
                rep_index INTEGER,
                duration REAL DEFAULT 0,
                up_time REAL DEFAULT 0,
                down_time REAL DEFAULT 0,
                max_angle REAL DEFAULT 0,
                min_angle REAL DEFAULT 0,
                range_score REAL DEFAULT 0,
                speed_score REAL DEFAULT 0,
                stability_score REAL DEFAULT 0,
                error_type TEXT DEFAULT 'none',
                created_at TEXT
            )
            """
        )
        cur.execute(
            """
            CREATE TABLE IF NOT EXISTS ai_feedback (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                session_id TEXT,
                prompt TEXT,
                reply TEXT,
                created_at TEXT
            )
            """
        )
        cur.execute("CREATE INDEX IF NOT EXISTS idx_rep_session ON rep_record(session_id)")
        cur.execute("CREATE INDEX IF NOT EXISTS idx_session_created ON workout_session(created_at)")
        cur.execute(
            """
            INSERT OR IGNORE INTO user_profile(id, name, updated_at)
            VALUES (1, '体验用户', ?)
            """,
            (now_iso(),),
        )
        cur.execute(
            """
            INSERT OR IGNORE INTO device_status(device_id, device_name, online, battery, firmware_version, last_seen)
            VALUES ('dumbbell_001', 'ESP32-S3 智能哑铃', 0, 100, 'v0.1.0', ?)
            """,
            (now_iso(),),
        )
        conn.commit()


def clear_demo_data() -> None:
    """清空训练相关数据。用于比赛演示模式：每次启动服务器都从一次新训练开始。"""
    with get_conn() as conn:
        conn.execute("DELETE FROM ai_feedback")
        conn.execute("DELETE FROM rep_record")
        conn.execute("DELETE FROM workout_session")
        conn.execute("UPDATE device_status SET online=0, last_seen=''")
        conn.commit()
