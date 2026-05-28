# 道士语音罗盘助手（DeepSeek）

这个脚本会：

1. 用麦克风收听客户问题（中文语音识别）  
2. 从你的 ESP32 罗盘串口读取实时方位  
3. 调用 DeepSeek 模型，用“道士顾问”风格输出解答

## 1) 安装依赖

```bash
cd "/home/amd/下载/dev/nora buildup/m5-bagua-compass/host-assistant"
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
```

> Linux 上 `pyaudio` 若安装失败，可先执行：  
> `sudo apt install portaudio19-dev python3-pyaudio`

## 2) 配置环境变量

推荐使用环境变量，不要把密钥写进代码仓库：

```bash
export DEEPSEEK_API_KEY="你的key"
export DEEPSEEK_BASE_URL="https://api.deepseek.com"
export DEEPSEEK_MODEL="deepseek-v4-pro"
export COMPASS_SERIAL_PORT="/dev/ttyACM0"
export COMPASS_BAUD="115200"
```

## 3) 运行

```bash
cd "/home/amd/下载/dev/nora buildup/m5-bagua-compass/host-assistant"
source .venv/bin/activate
python daoist_voice_assistant.py
```

运行后按回车开始录音，`q` 退出。

## 注意

- 你的板子程序要持续通过串口输出这一类行（本项目已具备）：
  - `Heading:... Bagua:...(...) Pitch:... Roll:...`
- 该助手是文化解释与建议工具，不替代医疗、法律、投资等专业意见。
