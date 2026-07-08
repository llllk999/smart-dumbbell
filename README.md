# Smart Dumbbell

基于 ESP32-S3 的智能哑铃姿态纠正与大模型私教系统。项目包含 ESP32 端程序、FastAPI 后端、Web 展示页面和本地语音资源工具，可用于训练计数、姿态纠错、语音交互和训练报告展示。

## 功能简介

- ESP32-S3 采集 MPU6050 姿态数据，支持哑铃弯举、侧平举、前平举三类动作。
- 端侧完成动作计数、有效次数统计、幅度不足、下放过快、晃动过大等判断。
- OLED 显示当前次数、角度、训练状态和在线/离线状态。
- MAX98357A 扬声器输出提示音和中文语音反馈；正确动作使用短提示音，错误动作使用语音纠正。
- INMP441 麦克风采集语音指令，支持唤醒、项目选择、结束训练和次数查询。
- 在线模式下通过 HTTP 上传训练数据，网页端通过 WebSocket 实时刷新。
- 训练结束后，后端生成训练总结，并可转换为 WAV 下发到 ESP32 端播放。
- 离线模式下，设备仍可独立完成本地计数、OLED 显示和基础语音提示。

## 目录结构

```text
smart-dumbbell/
├─ backend/                  FastAPI 后端服务
├─ frontend/                 Web 展示页面
├─ esp32_example/            ESP32-S3 Arduino 工程
├─ tools/                    本地语音 WAV 生成工具
├─ docs/                     部署说明
├─ data/                     后端运行数据目录
├─ audio_cache/              后端语音缓存目录
├─ run.bat                   Windows 启动脚本
├─ run_server_auto_setup.bat Windows 自动环境配置启动脚本
├─ requirements.txt          Python 依赖
└─ .env.example              环境变量示例
```

## 硬件连接

| 模块 | 信号 | ESP32-S3 引脚 |
|---|---|---|
| OLED / MPU6050 | SDA | IO11 |
| OLED / MPU6050 | SCL | IO12 |
| MPU6050 | INT | IO10 |
| MAX98357A | BCLK | IO15 |
| MAX98357A | LRC/WS | IO16 |
| MAX98357A | DIN | IO7 |
| INMP441 | SCK | IO5 |
| INMP441 | WS | IO4 |
| INMP441 | SD | IO6 |
| 音量键 + | KEY | IO13 |
| 音量键 - | KEY | IO14 |

## 后端启动

1. 安装 Python 3.10 或以上版本。
2. 复制 `.env.example` 为 `.env`，并填写自己的 `VOLCENGINE_API_KEY` 和 `DEEPSEEK_MODEL`。
3. 在工程根目录双击 `run_server_auto_setup.bat`。首次运行会自动创建虚拟环境并安装依赖。
4. 启动成功后，浏览器访问 `http://127.0.0.1:8000` 或终端中显示的局域网地址。
5. ESP32 程序中的 `SERVER` 地址需要改成电脑的局域网地址，例如 `http://192.168.1.100:8000`。

## ESP32 程序上传

1. 打开 `esp32_example/SmartDumbbell_CurlCounter_LowLatency_Final/SmartDumbbell_CurlCounter_LowLatency_Final.ino`。
2. 在 Arduino IDE 中选择对应的 ESP32-S3 开发板。
3. 修改 `WIFI_SSID`、`WIFI_PASS` 和 `SERVER`。
4. 上传主程序。
5. 如果修改了 `data/voice` 中的语音文件，需要重新上传 LittleFS 数据。

## 现场演示流程

1. 启动后端网页，确认系统自检、WebSocket 和设备心跳状态正常。
2. ESP32 上电后保持静止，等待 MPU6050 校准完成。
3. 通过语音或按键选择训练项目。
4. 训练过程中观察 OLED、喇叭反馈和网页实时数据。
5. 长按双键或使用语音指令结束训练，网页生成训练报告，ESP32 播放训练总结。

## 开源前注意

- 不要提交 `.env`、真实 WiFi 密码、真实 API Key、数据库文件和语音缓存。
- `.env.example`、Arduino 代码中的网络配置只保留示例值。
- 如果密钥曾经被提交到公开仓库，建议立即在控制台重新生成密钥。

## License

本项目采用 MIT License，详见 `LICENSE` 文件。
