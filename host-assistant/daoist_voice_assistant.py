import os
import re
import time
from dataclasses import dataclass
from typing import Optional

import serial
import speech_recognition as sr
from openai import OpenAI


@dataclass
class CompassSnapshot:
    heading: float
    trigram: str
    direction: str
    pitch: float
    roll: float
    raw_line: str


class CompassReader:
    def __init__(self, port: str, baud: int = 115200, timeout: float = 0.25):
        self._ser = serial.Serial(port, baudrate=baud, timeout=timeout)
        self._last: Optional[CompassSnapshot] = None

    def close(self):
        try:
            self._ser.close()
        except Exception:
            pass

    def read_latest(self, budget_s: float = 1.0) -> Optional[CompassSnapshot]:
        start = time.time()
        while time.time() - start < budget_s:
            line = self._ser.readline().decode("utf-8", errors="ignore").strip()
            if not line:
                continue
            snap = self._parse_line(line)
            if snap:
                self._last = snap
        return self._last

    @staticmethod
    def _parse_line(line: str) -> Optional[CompassSnapshot]:
        # Example:
        # Heading: 123.4  Bagua:Qian(NW)  Pitch:  1.2  Roll: -0.8
        pattern = (
            r"Heading:\s*([-\d.]+)\s+Bagua:\s*([A-Za-z]+)\(([^)]+)\)"
            r"\s+Pitch:\s*([-\d.]+)\s+Roll:\s*([-\d.]+)"
        )
        m = re.search(pattern, line)
        if not m:
            return None
        return CompassSnapshot(
            heading=float(m.group(1)),
            trigram=m.group(2),
            direction=m.group(3),
            pitch=float(m.group(4)),
            roll=float(m.group(5)),
            raw_line=line,
        )


SYSTEM_PROMPT = """你是“玄衡子”，一位理性、温和、负责任的中国道士顾问。
你的回答风格：
1) 先共情，再给结论，再给可执行建议。
2) 语言简洁、平实，不夸张，不恐吓。
3) 要把“罗盘实时方位数据”融入解释，但不能装神弄鬼。
4) 如果用户问题涉及医疗、法律、投资等高风险场景，明确提醒咨询专业人士。

你会拿到：
- 用户语音转写后的问题文本
- 当前罗盘数据（角度、卦位、方位、姿态）

回答格式（严格）：
【观】
一句话理解用户处境

【解】
2-4 句：结合当前方位与八卦含义给出解释

【行】
1-3 条可执行建议（短句）
"""


def build_user_prompt(question: str, snap: Optional[CompassSnapshot]) -> str:
    if snap:
        compass_block = (
            f"当前罗盘数据：\n"
            f"- heading: {snap.heading:.1f}°\n"
            f"- trigram: {snap.trigram}\n"
            f"- direction: {snap.direction}\n"
            f"- pitch: {snap.pitch:.1f}\n"
            f"- roll: {snap.roll:.1f}\n"
        )
    else:
        compass_block = "当前罗盘数据：暂无（串口未读取到有效数据）\n"

    return f"{compass_block}\n用户问题：{question}"


def recognize_once(recognizer: sr.Recognizer, mic: sr.Microphone) -> Optional[str]:
    with mic as source:
        recognizer.adjust_for_ambient_noise(source, duration=0.6)
        print("🎤 请说话（约 8 秒内）...")
        audio = recognizer.listen(source, timeout=8, phrase_time_limit=12)
    try:
        text = recognizer.recognize_google(audio, language="zh-CN")
        return text.strip()
    except sr.UnknownValueError:
        return None
    except sr.RequestError as e:
        print(f"语音识别服务错误: {e}")
        return None


def main():
    api_key = os.getenv("DEEPSEEK_API_KEY", "").strip()
    base_url = os.getenv("DEEPSEEK_BASE_URL", "https://api.deepseek.com").strip()
    model = os.getenv("DEEPSEEK_MODEL", "deepseek-v4-pro").strip()
    serial_port = os.getenv("COMPASS_SERIAL_PORT", "/dev/ttyACM0").strip()
    serial_baud = int(os.getenv("COMPASS_BAUD", "115200").strip())

    if not api_key:
        raise RuntimeError("缺少 DEEPSEEK_API_KEY 环境变量。")

    client = OpenAI(api_key=api_key, base_url=base_url)
    recognizer = sr.Recognizer()
    mic = sr.Microphone()

    compass = None
    try:
        compass = CompassReader(serial_port, serial_baud)
        print(f"✅ 串口已连接: {serial_port} @ {serial_baud}")
    except Exception as e:
        print(f"⚠️ 串口未连接，将继续仅语音问答: {e}")

    print("—— 道士模式已启动 ——")
    print("输入 q + 回车 可退出")

    while True:
        cmd = input("\n按回车开始聆听，或输入 q 退出: ").strip().lower()
        if cmd == "q":
            break

        question = recognize_once(recognizer, mic)
        if not question:
            print("未识别到清晰语音，请重试。")
            continue
        print(f"📝 识别文本: {question}")

        snap = compass.read_latest(1.0) if compass else None
        if snap:
            print(f"🧭 罗盘: {snap.raw_line}")
        else:
            print("🧭 罗盘: 暂无有效数据")

        user_prompt = build_user_prompt(question, snap)
        resp = client.chat.completions.create(
            model=model,
            temperature=0.7,
            messages=[
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": user_prompt},
            ],
        )
        answer = resp.choices[0].message.content
        print("\n===== 玄衡子答 =====")
        print(answer)

    if compass:
        compass.close()
    print("已退出。")


if __name__ == "__main__":
    main()
