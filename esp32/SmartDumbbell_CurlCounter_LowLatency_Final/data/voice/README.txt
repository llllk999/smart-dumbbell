ESP32 LittleFS 本地语音目录

本目录用于存放设备端播放的 WAV 文件。语音文件需先生成，再通过 LittleFS 上传到 ESP32。

需要的文件：
start.wav
keep_still.wav
online.wav
offline.wav
start_train.wav
network_lost.wav
network_recover.wav
range_low.wav
too_fast.wav
unstable.wav
side.wav
finish.wav
volume_up.wav
volume_down.wav
wake_ready.wav
select_exercise.wav

生成方法：
双击项目根目录下的 tools\generate_local_voice_wavs.bat。

WAV 格式：
16kHz / 16bit / mono / PCM WAV

上传方法：
Arduino IDE 打开 .ino 后，执行 ESP32 LittleFS Data Upload，上传整个 data 目录。

注意：
1. data 文件夹必须和 .ino 同级。
2. 正确动作使用短提示音，不需要 valid.wav。
3. 如果只改主程序，不需要重新上传 LittleFS。
