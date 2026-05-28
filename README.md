# M5 Daoist Compass

On-device voice Daoist assistant for **M5Stack CoreS3**:
- reads heading and Bagua sector from onboard sensors
- records voice from onboard microphone
- uses Soniox STT for transcription
- uses DeepSeek for Daoist-style guidance

## Hardware

- M5Stack CoreS3
- USB cable
- WiFi network

## Firmware Setup (PlatformIO)

1. Open this folder in PlatformIO / VSCode.
2. Copy `src/secrets.h.example` to `src/secrets.h`.
3. Fill your credentials in `src/secrets.h`:
   - `WIFI_SSID`
   - `WIFI_PASS`
   - `SONIOX_API_KEY`
   - `DEEPSEEK_API_KEY`
4. Build and upload:
   - `pio run -t upload`

## Usage

- Tap the CoreS3 screen to start listening.
- Speak for around 5 seconds.
- Wait for STT + LLM processing.
- Read the answer on screen.
- Tap again to return.

## Security Notes

- Never commit `src/secrets.h`.
- Rotate API keys if they were previously exposed.
- `.pio/` build artifacts are ignored by `.gitignore`.
