import os
from typing import Dict, Any, List

import requests
from dotenv import load_dotenv

load_dotenv()

DEFAULT_API_URL = "https://ark.cn-beijing.volces.com/api/v3/chat/completions"


def call_deepseek(messages: List[Dict[str, str]], timeout: int = 60) -> str:
    """调用火山引擎 Ark Chat Completions。

    如果没有配置 VOLCENGINE_API_KEY，返回本地示例回复，便于先完成联调。
    """
    api_key = os.getenv("VOLCENGINE_API_KEY", "").strip()
    model = os.getenv("DEEPSEEK_MODEL", "ep-20260703110010-c5rbr").strip()
    api_url = os.getenv("DEEPSEEK_API_URL", DEFAULT_API_URL).strip()

    if not api_key or api_key == "your_volcengine_api_key_here":
        return "本次训练完成得不错，动作整体比较稳定。后半组略有速度加快，建议下一组放慢下放过程，保持离心控制，不要为了追求次数牺牲动作质量。"

    payload = {
        "model": model,
        "messages": messages,
        "temperature": 0.7,
    }
    headers = {
        "Content-Type": "application/json",
        "Authorization": f"Bearer {api_key}",
    }
    resp = requests.post(api_url, json=payload, headers=headers, timeout=timeout)
    resp.raise_for_status()
    result: Dict[str, Any] = resp.json()
    return result["choices"][0]["message"]["content"]


def build_workout_prompt(profile: Dict[str, Any], session: Dict[str, Any]) -> str:
    return f"""
你是一名专业但表达自然的健身私教。请根据智能哑铃上传的数据，生成一段适合智能哑铃喇叭语音播报和网页展示的训练评价。

用户画像：
- 昵称：{profile.get('name', '用户')}
- 年龄：{profile.get('age', '')}
- 身高：{profile.get('height', '')} cm
- 体重：{profile.get('weight', '')} kg
- 训练目标：{profile.get('goal', '')}
- 训练水平：{profile.get('level', '')}
- 当前哑铃重量：{profile.get('dumbbell_weight', '')} kg

本次训练数据：
- 动作类型：{session.get('exercise', '')}
- 总次数：{session.get('total_reps', 0)} 次
- 有效次数：{session.get('valid_reps', 0)} 次
- 综合评分：{session.get('overall_score', 0)} 分
- 幅度评分：{session.get('range_score', 0)} 分
- 速度评分：{session.get('speed_score', 0)} 分
- 稳定性评分：{session.get('stability_score', 0)} 分
- 平均上举时间：{session.get('avg_up_time', 0)} 秒
- 平均下放时间：{session.get('avg_down_time', 0)} 秒
- 幅度不足次数：{session.get('error_range_not_enough', 0)} 次
- 下放过快次数：{session.get('error_down_too_fast', 0)} 次
- 抖动明显次数：{session.get('error_shake_too_much', 0)} 次
- 主要问题：{session.get('main_problem', '')}

输出要求：
1. 不要输出表格，不要输出 Markdown；
2. 语气像真实私教，先肯定表现，再指出主要问题，最后给下一组建议；
3. 文字控制在 100 到 180 个汉字；
4. 必须包含完成次数、有效次数、主要问题和下一组建议；
5. 只输出一段中文，不要标题，不要编号，不要 Markdown，适合直接通过 ESP32 喇叭语音播报。
""".strip()
