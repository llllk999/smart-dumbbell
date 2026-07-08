from __future__ import annotations

import os
import re
import subprocess
import tempfile
from pathlib import Path


_ZH_DIGITS = {
    "0": "零",
    "1": "一",
    "2": "二",
    "3": "三",
    "4": "四",
    "5": "五",
    "6": "六",
    "7": "七",
    "8": "八",
    "9": "九",
}


def _small_number_to_zh(num: int) -> str:
    """把 0~999 的数字转成适合中文语音朗读的简短形式。"""
    if num == 0:
        return "零"
    if num < 0:
        return "负" + _small_number_to_zh(-num)
    if num < 10:
        return _ZH_DIGITS[str(num)]
    if num < 20:
        return "十" + (_ZH_DIGITS[str(num % 10)] if num % 10 else "")
    if num < 100:
        tens, ones = divmod(num, 10)
        return _ZH_DIGITS[str(tens)] + "十" + (_ZH_DIGITS[str(ones)] if ones else "")
    hundreds, rest = divmod(num, 100)
    if rest == 0:
        return _ZH_DIGITS[str(hundreds)] + "百"
    if rest < 10:
        return _ZH_DIGITS[str(hundreds)] + "百零" + _ZH_DIGITS[str(rest)]
    return _ZH_DIGITS[str(hundreds)] + "百" + _small_number_to_zh(rest)


def _replace_percent(match: re.Match[str]) -> str:
    n = int(match.group(1))
    return "百分之" + _small_number_to_zh(n)


def _replace_second(match: re.Match[str]) -> str:
    n = int(match.group(1))
    return _small_number_to_zh(n) + "秒"


def normalize_text_for_tts(text: str) -> str:
    """把总结改成更适合 SAPI 中文朗读的文本。"""
    text = re.sub(r"(\d+)%", _replace_percent, text)
    text = re.sub(r"(\d+)\s*秒", _replace_second, text)
    text = text.replace("/", "，")
    text = text.replace("：", "，")
    text = text.replace(":", "，")
    text = re.sub(r"[,，]{2,}", "，", text)
    # 句号比逗号停顿更自然，但不能太碎。把“下一组建议”前面加一次句号。
    text = text.replace("下一组建议，", "下一组建议：")
    text = text.replace("下一组建议:", "下一组建议：")
    text = text.replace("。下一组建议：", "。下一组建议：")
    return text.strip("，。 \t\r\n")


def clean_text_for_speech(text: str, max_chars: int = 180) -> str:
    """把训练总结清理成适合 ESP32 喇叭播报的纯文本，并限制长度。"""
    if not text:
        return ""
    text = re.sub(r"```[\s\S]*?```", "", text)
    text = re.sub(r"[#*_`>]+", "", text)
    text = re.sub(r"https?://\S+", "", text)
    # 保留正常标点，不再把所有空白都强制变成逗号，避免 SAPI 朗读一顿一顿。
    text = re.sub(r"[\r\n]+", "。", text)
    text = re.sub(r"\s+", "", text)
    text = text.replace("；", "。")
    text = re.sub(r"[。]{2,}", "。", text)
    text = re.sub(r"[，]{2,}", "，", text)
    text = text.strip("，。 \t\r\n")
    if len(text) > max_chars:
        # 优先在句号处截断，尽量不要截半句话。
        cut = text[:max_chars]
        last_period = max(cut.rfind("。"), cut.rfind("！"), cut.rfind("？"))
        if last_period >= 60:
            text = cut[: last_period + 1]
        else:
            text = cut.rstrip("，。；;、 ") + "。"
    text = normalize_text_for_tts(text)
    if text and text[-1] not in "。！？":
        text += "。"
    return text


def generate_wav_with_windows_sapi(text: str, output_path: Path, *, rate: int | None = None, volume: int | None = None) -> None:
    """使用 Windows 本地 SAPI 语音引擎生成 16kHz/16bit/mono PCM WAV。

    1. 优先选择中文 SAPI 语音，避免默认英文语音逐字念中文；
    2. 默认语速提高到 2，声音更接近正常播报；
    3. 文本先做朗读清洗，减少机械停顿。
    """
    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    rate = int(os.getenv("SAPI_TTS_RATE", "2") if rate is None else rate)
    volume = int(os.getenv("SAPI_TTS_VOLUME", "100") if volume is None else volume)
    preferred_voice = os.getenv("SAPI_TTS_VOICE", "").strip()

    speak_text = normalize_text_for_tts(text)
    safe_text = speak_text.replace("'", "''")
    safe_out = str(output_path).replace("'", "''")
    safe_voice = preferred_voice.replace("'", "''")

    # 如果用户配置了 SAPI_TTS_VOICE，就优先用该名字；否则自动选择第一个中文语音。
    ps = f"""
Add-Type -AssemblyName System.Speech
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$preferredVoice = '{safe_voice}'
if ($preferredVoice -ne '') {{
    try {{ $synth.SelectVoice($preferredVoice) }} catch {{ Write-Host "Preferred voice not found: $preferredVoice" }}
}}
if ($preferredVoice -eq '') {{
    $zhVoice = $synth.GetInstalledVoices() | Where-Object {{
        $_.Enabled -and (
            $_.VoiceInfo.Culture.Name -like 'zh*' -or
            $_.VoiceInfo.Name -match 'Huihui|Kangkang|Yaoyao|Chinese|China|Hanhan|Microsoft Huihui|Xiaoxiao|Yunxi'
        )
    }} | Select-Object -First 1
    if ($zhVoice -ne $null) {{
        $synth.SelectVoice($zhVoice.VoiceInfo.Name)
        Write-Host "Selected voice: $($zhVoice.VoiceInfo.Name) / $($zhVoice.VoiceInfo.Culture.Name)"
    }} else {{
        Write-Host "WARNING: No Chinese SAPI voice found. Current default voice may sound unnatural."
    }}
}}
$format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$synth.Rate = {rate}
$synth.Volume = {volume}
$synth.SetOutputToWaveFile('{safe_out}', $format)
$synth.Speak('{safe_text}')
$synth.Dispose()
""".strip()

    with tempfile.NamedTemporaryFile("w", suffix=".ps1", delete=False, encoding="utf-8-sig") as f:
        f.write(ps)
        script_path = f.name

    try:
        completed = subprocess.run(
            ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script_path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=int(os.getenv("SAPI_TTS_TIMEOUT_SEC", "120")),
        )
        if completed.stdout:
            print(completed.stdout.strip())
        if completed.returncode != 0:
            raise RuntimeError((completed.stderr or completed.stdout or "PowerShell SAPI TTS failed").strip())
        if not output_path.exists() or output_path.stat().st_size < 1000:
            raise RuntimeError("SAPI TTS output wav is empty or missing")
    finally:
        try:
            os.unlink(script_path)
        except OSError:
            pass
