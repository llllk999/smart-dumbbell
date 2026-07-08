from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from backend.app.tts_client import generate_wav_with_windows_sapi  # noqa: E402

OUT_DIR = ROOT / "esp32_example" / "SmartDumbbell_CurlCounter_LowLatency_Final" / "data" / "voice"

VOICE_LINES = {
    # 本地固定提示保持短句风格，减少训练过程中的语音打扰。
    "start.wav": "系统启动。",
    "select_exercise.wav": "请选择训练项目。可以说，智能哑铃，哑铃弯举。智能哑铃，侧平举。智能哑铃，前平举。",
    "wake_ready.wav": "我在，请说指令。",
    "keep_still.wav": "请保持哑铃静止，正在校准。",
    "online.wav": "网络已连接，进入在线训练模式。",
    "offline.wav": "网络未连接，进入离线本地模式。",
    "start_train.wav": "开始训练。",
    "network_lost.wav": "网络连接异常，已切换本地模式。",
    "network_recover.wav": "网络已恢复。",
    "range_low.wav": "动作幅度不足。",
    "too_fast.wav": "下放过快，请控制速度。",
    "unstable.wav": "动作不稳定，请减少晃动。",
    "side.wav": "左右偏移过大，请保持轨迹稳定。",
    "finish.wav": "已结束训练。",
    "volume_up.wav": "音量加。",
    "volume_down.wav": "音量减。",
}


def main() -> int:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    print("Local voice output:", OUT_DIR)
    print("正确动作使用短提示音，不需要生成 valid.wav。")
    for filename, text in VOICE_LINES.items():
        out = OUT_DIR / filename
        print(f"Generating {filename}: {text}")
        generate_wav_with_windows_sapi(text, out, rate=2, volume=100)
    print("\nDone. Next step: use Arduino IDE ESP32 LittleFS Data Upload to upload the data folder.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
