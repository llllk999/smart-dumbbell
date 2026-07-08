// Arduino IDE 会在编译前处理函数原型。
// 如果函数参数里使用自定义结构体，必须先做前向声明，否则会出现
// LiveSnapshot / RepEvent / FinishSummary does not name a type 的编译错误。
struct ExerciseAlgoConfig;
struct LiveSnapshot;
struct RepEvent;
struct FinishSummary;
#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "driver/i2s.h"
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <FS.h>
#include <LittleFS.h>

// =====================================================
// 需要你修改的配置
// =====================================================
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// 改成你电脑运行 FastAPI 后端的局域网 IP
// 例如：http://192.168.1.100:8000
const char* SERVER = "http://YOUR_SERVER_IP:8000";


// =====================================================
// 在线 / 离线自动模式
// =====================================================
// 1 = 自动在线/离线：开机先尝试 WiFi + 后端，成功则在线；超时则本地离线训练。
// 0 = 强制离线：不连接 WiFi，只在 ESP32/OLED 上本地计数和提示。
// 注意：离线模式没有网页数据和云端训练总结。
#define ONLINE_CLOUD_MODE 1

// 1 = 优先播放 LittleFS 里的 16kHz/16bit 中文 WAV；0 = 只使用提示音。
// WAV 文件放在 data/voice/ 下，通过 LittleFS 上传到 ESP32。
// 注意：正确动作 VOICE_REP_VALID 固定只播放短提示音，不再播放 valid.wav，避免训练中反复语音打扰。
// 音量键已拆成 VOICE_VOLUME_UP / VOICE_VOLUME_DOWN，对应 volume_up.wav / volume_down.wav。
#define USE_LITTLEFS_WAV_VOICE 1
bool littlefsOK = false;

// =====================================================
// OLED + MPU6050 I2C 引脚
// 你已经实测：SDA=IO11, SCL=IO12
// =====================================================
#define I2C_SDA 11
#define I2C_SCL 12

// =====================================================
// MAX98357 喇叭引脚
// 你已经实测：BCLK=IO15, WS=IO16, DOUT=IO7
// =====================================================
#define SPK_BCLK 15
#define SPK_WS   16
#define SPK_DOUT 7
#define I2S_SPK_PORT I2S_NUM_0
#define TONE_SAMPLE_RATE 16000

// =====================================================
// INMP441 麦克风语音指令
// 已根据单独测试结果确认：SCK=IO5, WS=IO4, SD=IO6，双声道读取时有效数据在 CH0。
// 工作方式：不需要按键，检测到较明显的人声后自动录音；说完自动停止并立刻上传后端。
// ESP32 本地不播“未检测到唤醒词”，只有后端识别到唤醒词/有效指令后才会反馈。
// 默认唤醒词改为“智能哑铃”，网页端可修改后端识别唤醒词。
// 推荐说法：智能哑铃，哑铃弯举 / 智能哑铃，侧平举 / 智能哑铃，前平举 / 结束训练 / 我做了多少次。
// =====================================================
#define ENABLE_MIC_VOICE_COMMAND 1
#define MIC_BCLK 5
#define MIC_WS   4
#define MIC_SD   6
#define I2S_MIC_PORT I2S_NUM_1
#define MIC_SAMPLE_RATE 16000
#define MIC_READ_SAMPLES 1024
// 语音识别加速版：不再固定录 4 秒，而是“检测到说话 -> 说完自动停止 -> 立即上传”。
// 这样短指令通常 1~2 秒录完，比固定 4 秒反馈更快。
#define VOICE_RECORD_MAX_MS 3000
#define VOICE_RECORD_MIN_MS 650
#define VOICE_RECORD_SILENCE_MS 550
// 麦克风单独测试中安静值约 4000~6000，语音会明显升高。
// 普通噪声即使触发上传也不会播报反馈，只有识别到唤醒词/有效指令才会反馈。
#define VOICE_DETECT_THRESHOLD 12000
#define VOICE_FOLLOWUP_DETECT_THRESHOLD 8000
#define VOICE_RECORD_SILENCE_THRESHOLD 9000
#define VOICE_DETECT_WINDOWS 1
#define VOICE_COMMAND_COOLDOWN_MS 1500
// 语音二段式跟随窗口：只说“智能哑铃”后，设备回复“我在”，随后几秒内可以只说“弯举/结束/次数”，不必再带唤醒词。
#define VOICE_FOLLOWUP_WINDOW_MS 12000
#define MIC_PCM_GAIN 4
#define PRINT_SENSOR_SERIAL 0
#define MIC_LEVEL_DEBUG_INTERVAL_MS 2000

// =====================================================
// 音量按键
// 默认：按下接 GND，使用 INPUT_PULLUP
// 短按：音量 + / 音量 -
// 训练中：两个键同时长按 1.5 秒，结束本组训练并上传总结
// 结束后：两个键同时短按或长按，重新开始下一组训练
// 重要：双键操作不会再触发音量调节
// =====================================================
#define VOL_UP_PIN   13
#define VOL_DOWN_PIN 14
int volumeLevel = 5;   // 1 ~ 10，默认音量改为 5
unsigned long lastKeyMs = 0;
const unsigned long KEY_DEBOUNCE_MS = 180;

bool bothKeyPressed = false;
unsigned long bothKeyStartMs = 0;
const unsigned long FINISH_LONG_PRESS_MS = 1500;

// =====================================================
// OLED 配置
// =====================================================
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDR 0x3C
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// =====================================================
// MPU6050 配置
// =====================================================
#define MPU_ADDR 0x68
#define MPU_REG_PWR_MGMT_1   0x6B
#define MPU_REG_SMPLRT_DIV   0x19
#define MPU_REG_CONFIG       0x1A
#define MPU_REG_GYRO_CONFIG  0x1B
#define MPU_REG_ACCEL_CONFIG 0x1C
#define MPU_REG_ACCEL_XOUT_H 0x3B
#define MPU_REG_WHO_AM_I     0x75

int16_t rawAx, rawAy, rawAz;
int16_t rawTemp;
int16_t rawGx, rawGy, rawGz;

float ax, ay, az;
float gx, gy, gz;
float roll = 0.0f;
float pitch = 0.0f;
float gyroOffsetX = 0.0f;
float gyroOffsetY = 0.0f;
float gyroOffsetZ = 0.0f;

// =====================================================
// 训练与计数参数
// =====================================================
// 动态基准：开机时以用户起始握持姿态作为 0 点
float baseRoll = 0.0f;
float basePitch = 0.0f;
bool baseReady = false;

// 原始相对角度与滤波角度
float rawMainAngle = 0.0f;      // Roll 相对起始姿态，表示前后弯举幅度
float rawSideAngle = 0.0f;      // Pitch 相对起始姿态，表示左右偏移
float filteredMainAngle = 0.0f;
float filteredSideAngle = 0.0f;
bool angleFilterReady = false;

// 一阶低通滤波系数：越小越平滑，越大响应越快
const float ANGLE_FILTER_ALPHA = 0.16f;
const float SIDE_FILTER_ALPHA  = 0.18f;

// 阈值滞回：进入和退出用不同阈值，避免在边界附近来回跳变
const float LOW_ENTER_ANGLE_DEG  = 22.0f;  // 超过它，认为离开底部并开始动作
const float LOW_EXIT_ANGLE_DEG   = 12.0f;  // 低于它，认为真正回到底部
const float HIGH_ENTER_ANGLE_DEG = 55.0f;  // 超过它，认为接近高位
const float HIGH_EXIT_ANGLE_DEG  = 45.0f;  // 低于它，认为离开高位

// 有效动作与错误判断参数
const float MIN_COUNT_RANGE_DEG  = 25.0f;  // 小于这个幅度的抖动不计为一次动作
const float MIN_VALID_RANGE_DEG  = 45.0f;  // 小于这个幅度，计为“幅度不足”
const float SIDE_WARN_ANGLE_DEG  = 12.0f;  // 左右偏移提示阈值
const float SIDE_BAD_ANGLE_DEG   = 20.0f;  // 左右偏移过大，判为不稳定

const unsigned long TOP_HOLD_MS      = 120; // 高位保持，防止瞬间越过阈值误判到顶
const unsigned long MIN_REP_TIME_MS  = 800; // 太短的动作一般是误触发或甩动
const unsigned long MIN_UP_TIME_MS   = 300;
const unsigned long MIN_DOWN_TIME_MS = 600;

const float SHAKE_GYRO_LIMIT      = 180.0f;
const int   SHAKE_COUNT_LIMIT     = 5;

struct ExerciseAlgoConfig {
  const char* debugName;
  float lowEnterAngleDeg;
  float lowExitAngleDeg;
  float highEnterAngleDeg;
  float highExitAngleDeg;
  float minCountRangeDeg;
  float minValidRangeDeg;
  float sideWarnAngleDeg;
  float sideBadAngleDeg;
  unsigned long topHoldMs;
  unsigned long minRepTimeMs;
  unsigned long minUpTimeMs;
  unsigned long minDownTimeMs;
  float shakeGyroLimit;
  int shakeCountLimit;
};

// 三个项目独立参数。先保证比赛演示稳定，后续可根据实测再微调。
// 弯举：roll 为主，pitch 作为左右偏移。
const ExerciseAlgoConfig CFG_CURL = {
  "curl",
  LOW_ENTER_ANGLE_DEG, LOW_EXIT_ANGLE_DEG, HIGH_ENTER_ANGLE_DEG, HIGH_EXIT_ANGLE_DEG,
  MIN_COUNT_RANGE_DEG, MIN_VALID_RANGE_DEG, SIDE_WARN_ANGLE_DEG, SIDE_BAD_ANGLE_DEG,
  TOP_HOLD_MS, MIN_REP_TIME_MS, MIN_UP_TIME_MS, MIN_DOWN_TIME_MS,
  SHAKE_GYRO_LIMIT, SHAKE_COUNT_LIMIT
};

// 侧平举：pitch 为主，roll 作为轨迹偏移；抬到接近肩高才算标准。
const ExerciseAlgoConfig CFG_LATERAL_RAISE = {
  "lateral_raise",
  18.0f, 10.0f, 58.0f, 46.0f,
  24.0f, 48.0f, 16.0f, 25.0f,
  160, 900, 360, 650,
  190.0f, 6
};

// 前平举：对哑铃安装方向更宽容，主轴自动取 roll/pitch 变化较大的那一路。
const ExerciseAlgoConfig CFG_FRONT_RAISE = {
  "front_raise",
  18.0f, 10.0f, 56.0f, 44.0f,
  24.0f, 46.0f, 15.0f, 23.0f,
  160, 900, 350, 650,
  190.0f, 6
};


#define STATE_IDLE     0
#define STATE_UP       1
#define STATE_TOP      2
#define STATE_DOWN     3
#define STATE_FINISHED 4
int curlState = STATE_IDLE;

const char* stateName = "IDLE";
String currentError = "none";
String rangeState = "normal";
String speedState = "normal";

int repCount = 0;
int validCount = 0;
int errorRangeNotEnough = 0;
int errorDownTooFast = 0;
int errorShakeTooMuch = 0;

float sumRangeScore = 0.0f;
float sumSpeedScore = 0.0f;
float sumStabilityScore = 0.0f;
float sumUpTime = 0.0f;
float sumDownTime = 0.0f;

unsigned long repStartMs = 0;
unsigned long topReachMs = 0;
float repMinAngle = 999.0f;
float repMaxAngle = 0.0f;
float repMaxGyro = 0.0f;
float repMaxSideAngle = 0.0f;
int repShakeCount = 0;
float repStabilitySum = 0.0f;
int repStabilitySamples = 0;
bool repReachedTop = false;
unsigned long topCandidateStartMs = 0;

// 错误提示保持一段时间，避免下一次 loop 马上清成 none，OLED 看不到
unsigned long errorHoldUntilMs = 0;
const unsigned long ERROR_HOLD_MS = 1600;

// =====================================================
// 运行状态
// =====================================================
volatile bool wifiOK = false;
volatile bool serverOK = false;
volatile bool workoutStarted = false;
volatile bool finishUploaded = false;
int httpFailCount = 0;

// 内部运行模式：网页上主要显示在线/离线，ESP32 内部保留连接中/重连中，避免刚上电误判。
#define MODE_CONNECTING  0
#define MODE_ONLINE      1
#define MODE_OFFLINE     2
#define MODE_RECONNECTING 3
volatile int systemRunMode = MODE_CONNECTING;
volatile bool trainingEnabled = false;

// 网络训练会话控制：
// 上电不自动创建训练 session；必须先选择训练项目，校准后才创建第一组 session。
volatile bool workoutSessionNeedsStart = false;
volatile bool networkSessionResetRequested = false;

// =====================================================
// 训练项目选择流程
// 上电后先等待语音选择训练项目，再校准起始姿态并开始训练。
// 三个训练项目分别走独立阈值状态机：弯举、侧平举、前平举。
// =====================================================
#define EX_NONE          0
#define EX_CURL          1
#define EX_LATERAL_RAISE 2
#define EX_FRONT_RAISE   3
volatile uint8_t selectedExercise = EX_NONE;
volatile bool exerciseSelected = false;
char currentExerciseName[24] = "未选择";

const ExerciseAlgoConfig& currentExerciseConfig() {
  switch (selectedExercise) {
    case EX_LATERAL_RAISE: return CFG_LATERAL_RAISE;
    case EX_FRONT_RAISE: return CFG_FRONT_RAISE;
    case EX_CURL:
    default: return CFG_CURL;
  }
}

const unsigned long INITIAL_CONNECT_WAIT_MS = 8000;      // 开机最多等 8 秒判定在线/离线
const unsigned long SERVER_ONLINE_HOLD_MS = 8000;          // 单次 HTTP 波动不立刻离线：8 秒内有成功响应就认为后端仍可用
const unsigned long NETWORK_LOST_CONFIRM_MS = 1500;       // 后端健康窗口失效后，再确认 1.5 秒才提示掉线
const unsigned long RECONNECT_DISPLAY_MS = 10000;         // 重连中超过 10 秒后 OLED 显示本地离线
const unsigned long NETWORK_VOICE_COOLDOWN_MS = 12000;    // 网络提示语音冷却，避免反复播报
unsigned long networkLostStartMs = 0;
unsigned long lastNetworkVoiceMs = 0;
volatile unsigned long lastServerSuccessMs = 0;
volatile unsigned long lastServerFailMs = 0;
volatile uint16_t serverSuccessStreak = 0;
volatile uint16_t serverFailStreak = 0;

unsigned long lastMicros = 0;
unsigned long lastDisplayMs = 0;
unsigned long lastSerialMs = 0;
unsigned long lastModeCheckMs = 0;

// =====================================================
// 异步网络上传：解决 HTTP 阻塞导致 MPU6050/OLED 卡顿问题
// =====================================================
const unsigned long HEARTBEAT_INTERVAL_MS = 3000;
const unsigned long LIVE_UPLOAD_INTERVAL_MS = 150;    // 显示增强版：150ms 上传一次实时数据，WiFi配置与连接方式不变
const unsigned long START_RETRY_INTERVAL_MS = 3000;

portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;

struct LiveSnapshot {
  int repCount;
  int validCount;
  float currentAngle;
  float roll;
  float pitch;
  float gyroMag;
  float stability;
  char speedState[16];
  char rangeState[16];
  char currentError[28];
  char status[16];
  char stateName[12];
};

struct RepEvent {
  int repIndex;
  float duration;
  float upTime;
  float downTime;
  float maxAngle;
  float minAngle;
  float rangeScore;
  float speedScore;
  float stabilityScore;
  char errorType[28];
};

struct FinishSummary {
  int totalReps;
  int validReps;
  float overallScore;
  float rangeScore;
  float speedScore;
  float stabilityScore;
  float avgUpTime;
  float avgDownTime;
  int errorRangeNotEnough;
  int errorDownTooFast;
  int errorShakeTooMuch;
  char mainProblem[80];
};

LiveSnapshot liveSnapshot;
FinishSummary finishSummary;
volatile bool finishPending = false;

QueueHandle_t repQueue = NULL;
QueueHandle_t voiceQueue = NULL;

// 在线训练总结音频地址：训练结束后由后端返回，audioTask 读取后通过 ESP32 喇叭播放。
char pendingTrainingAudioUrl[192] = {0};

// 语音指令状态。pendingVoiceAction 由麦克风/网络任务设置，主 loop 执行，避免在后台任务里操作 OLED/I2C。
#define VACT_NONE    0
#define VACT_FINISH  1
#define VACT_RESTART 2
#define VACT_START   3
#define VACT_VOL_UP       4
#define VACT_VOL_DN       5
#define VACT_SELECT_CURL  6
#define VACT_SELECT_SIDE  7
#define VACT_SELECT_FRONT 8

volatile uint8_t pendingVoiceAction = VACT_NONE;
volatile bool micReady = false;
volatile bool voiceCommandBusy = false;
volatile unsigned long micMuteUntilMs = 0;
volatile unsigned long lastVoiceCommandMs = 0;
volatile unsigned long voiceFollowupUntilMs = 0;

// =====================================================
// 本地语音/提示音事件
// =====================================================
// 当前版本先做“本地固定提醒框架”：用不同提示音代表不同中文提醒，
// 串口会打印对应中文含义。后续如果加入 WAV 语音包，只需要替换 playVoiceEventPattern()。
#define VOICE_BOOT              1
#define VOICE_KEEP_STILL        2
#define VOICE_ONLINE            3
#define VOICE_OFFLINE           4
#define VOICE_START_TRAIN       5
#define VOICE_NETWORK_LOST      6
#define VOICE_NETWORK_RESTORED  7
#define VOICE_REP_VALID         8
#define VOICE_ERROR_RANGE       9
#define VOICE_ERROR_FAST        10
#define VOICE_ERROR_SHAKE       11
#define VOICE_ERROR_SIDE        12
#define VOICE_FINISH            13
#define VOICE_VOLUME_UP         14
#define VOICE_VOLUME_DOWN       15
#define VOICE_TRAINING_SUMMARY        16
#define VOICE_SELECT_EXERCISE   17
#define VOICE_WAKE_READY        18
#define VOICE_COUNT             19

// =====================================================
// 工具函数
// =====================================================
float accMagValue() {
  return sqrt(ax * ax + ay * ay + az * az);
}

float gyroMagValue() {
  return sqrt(gx * gx + gy * gy + gz * gz);
}

float clampFloat(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

float getVolumeGain() {
  return volumeLevel / 10.0f;
}

float angleDiffDeg(float a, float b) {
  float d = a - b;
  while (d > 180.0f) d -= 360.0f;
  while (d < -180.0f) d += 360.0f;
  return d;
}

float mainAngleValue() {
  if (!baseReady) return 0.0f;
  return filteredMainAngle;
}

float sideAngleValue() {
  if (!baseReady) return 0.0f;
  return filteredSideAngle;
}

void updateRelativeAngles() {
  if (!baseReady) return;

  float relRoll = fabs(angleDiffDeg(roll, baseRoll));
  float relPitch = fabs(angleDiffDeg(pitch, basePitch));

  // 根据训练项目选择主判断轴。
  // 1) 哑铃弯举：roll 变化作为弯曲幅度，pitch 作为偏移。
  // 2) 侧平举：pitch 变化作为抬臂幅度，roll 作为偏移。
  // 3) 前平举：不同安装方向下主轴可能不同，因此自动取 roll/pitch 中变化较大的一路作为抬举幅度。
  switch (selectedExercise) {
    case EX_LATERAL_RAISE:
      rawMainAngle = relPitch;
      rawSideAngle = relRoll;
      break;
    case EX_FRONT_RAISE:
      if (relRoll >= relPitch) {
        rawMainAngle = relRoll;
        rawSideAngle = relPitch;
      } else {
        rawMainAngle = relPitch;
        rawSideAngle = relRoll;
      }
      break;
    case EX_CURL:
    default:
      rawMainAngle = relRoll;
      rawSideAngle = relPitch;
      break;
  }

  if (!angleFilterReady) {
    filteredMainAngle = rawMainAngle;
    filteredSideAngle = rawSideAngle;
    angleFilterReady = true;
    return;
  }

  filteredMainAngle = (1.0f - ANGLE_FILTER_ALPHA) * filteredMainAngle + ANGLE_FILTER_ALPHA * rawMainAngle;
  filteredSideAngle = (1.0f - SIDE_FILTER_ALPHA) * filteredSideAngle + SIDE_FILTER_ALPHA * rawSideAngle;
}

void setErrorMessage(const String& err) {
  currentError = err;
  errorHoldUntilMs = millis() + ERROR_HOLD_MS;
}

float computeInstantStability(float gyroMag, float accMag) {
  float stability = 100.0f - gyroMag * 0.25f - fabs(accMag - 1.0f) * 35.0f;
  return clampFloat(stability, 0.0f, 100.0f);
}

void safeCopy(char* dst, size_t dstSize, const String& src) {
  if (dstSize == 0) return;
  src.toCharArray(dst, dstSize);
  dst[dstSize - 1] = '\0';
}

void safeCopyC(char* dst, size_t dstSize, const char* src) {
  if (dstSize == 0) return;
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

const char* runModeCode() {
  switch (systemRunMode) {
    case MODE_ONLINE: return "online";
    case MODE_OFFLINE: return "offline";
    case MODE_RECONNECTING: return "reconnecting";
    default: return "connecting";
  }
}

const char* runModeText() {
  switch (systemRunMode) {
    case MODE_ONLINE: return "在线云端模式";
    case MODE_OFFLINE: return "离线本地模式";
    case MODE_RECONNECTING: return "网络重连中";
    default: return "连接判定中";
  }
}

const char* runModeOledShort() {
  switch (systemRunMode) {
    case MODE_ONLINE: return "ON";
    case MODE_OFFLINE: return "OFF";
    case MODE_RECONNECTING: return "RE";
    default: return "CON";
  }
}

// finishWorkout / restartWorkout / showBootMessage 在后面定义，按键处理函数和重开训练函数会提前调用它。
void finishWorkout();
void restartWorkout();
void selectExerciseAndStart(uint8_t ex);
void showBootMessage(const char* line1, const char* line2);
void voiceCommandTask(void* pv);
void handlePendingVoiceAction();
void announceStartupModeAndExerciseSelect();

bool cloudReady() {
#if ONLINE_CLOUD_MODE
  return wifiOK && serverOK && workoutStarted;
#else
  return false;
#endif
}

// =====================================================
// 语音冷却：避免同一种提示在短时间内反复播报
// =====================================================
unsigned long lastVoiceMs[VOICE_COUNT] = {0};

const unsigned long VOICE_COOLDOWN_DEFAULT_MS = 5000;   // 错误提醒默认 5 秒内最多播一次
const unsigned long VOICE_COOLDOWN_VALID_MS   = 2000;   // 动作有效 2 秒内最多播一次
const unsigned long VOICE_COOLDOWN_NETWORK_MS = 12000;  // 网络变化 12 秒内最多播一次
const unsigned long VOICE_COOLDOWN_START_MS   = 3000;   // 启动/模式/开始训练类提示 3 秒内最多播一次
const unsigned long VOICE_COOLDOWN_VOLUME_MS  = 500;    // 音量提示 0.5 秒内最多播一次

unsigned long getVoiceCooldownMs(uint8_t eventId) {
  switch (eventId) {
    case VOICE_REP_VALID:
      return VOICE_COOLDOWN_VALID_MS;

    case VOICE_NETWORK_LOST:
    case VOICE_NETWORK_RESTORED:
      return VOICE_COOLDOWN_NETWORK_MS;

    case VOICE_BOOT:
    case VOICE_KEEP_STILL:
    case VOICE_ONLINE:
    case VOICE_OFFLINE:
    case VOICE_START_TRAIN:
    case VOICE_SELECT_EXERCISE:
      return VOICE_COOLDOWN_START_MS;

    case VOICE_VOLUME_UP:
    case VOICE_VOLUME_DOWN:
      return VOICE_COOLDOWN_VOLUME_MS;

    case VOICE_FINISH:
    case VOICE_TRAINING_SUMMARY:
      return 0;

    case VOICE_ERROR_RANGE:
    case VOICE_ERROR_FAST:
    case VOICE_ERROR_SHAKE:
    case VOICE_ERROR_SIDE:
      return VOICE_COOLDOWN_DEFAULT_MS;

    default:
      return VOICE_COOLDOWN_DEFAULT_MS;
  }
}

void enqueueVoice(uint8_t eventId, bool force = false) {
  if (voiceQueue == NULL) return;
  if (eventId <= 0 || eventId >= VOICE_COUNT) return;

  unsigned long nowMs = millis();

  if (!force) {
    unsigned long cooldown = getVoiceCooldownMs(eventId);
    if (cooldown > 0 && lastVoiceMs[eventId] > 0 && nowMs - lastVoiceMs[eventId] < cooldown) {
      return;
    }
  }

  lastVoiceMs[eventId] = nowMs;
  xQueueSend(voiceQueue, &eventId, 0);
}

// =====================================================
// 按键：短按调音量，双键长按结束。
// 这里按“按下到松开”判断短按，避免结束训练时顺便把音量调掉。
// =====================================================
#define BTN_NONE 0
#define BTN_UP_ONLY 1
#define BTN_DOWN_ONLY 2
#define BTN_BOTH 3

uint8_t keyPressType = BTN_NONE;
unsigned long keyPressStartMs = 0;
bool keyLongHandled = false;

void adjustVolume(bool up) {
  if (up) {
    if (volumeLevel < 10) volumeLevel++;
    Serial.print("Volume UP, level = ");
  } else {
    if (volumeLevel > 1) volumeLevel--;
    Serial.print("Volume DOWN, level = ");
  }
  Serial.println(volumeLevel);
  enqueueVoice(up ? VOICE_VOLUME_UP : VOICE_VOLUME_DOWN);
}

void handleButtons() {
  bool upPressed = digitalRead(VOL_UP_PIN) == LOW;
  bool downPressed = digitalRead(VOL_DOWN_PIN) == LOW;
  uint8_t nowType = BTN_NONE;
  if (upPressed && downPressed) nowType = BTN_BOTH;
  else if (upPressed) nowType = BTN_UP_ONLY;
  else if (downPressed) nowType = BTN_DOWN_ONLY;

  unsigned long nowMs = millis();

  if (keyPressType == BTN_NONE && nowType != BTN_NONE) {
    keyPressType = nowType;
    keyPressStartMs = nowMs;
    keyLongHandled = false;
    return;
  }

  if (keyPressType != BTN_NONE && nowType == BTN_BOTH && keyPressType != BTN_BOTH) {
    // 先按住一个键，再补按另一个键，也按“双键长按”处理，且不再触发单键音量。
    keyPressType = BTN_BOTH;
    keyPressStartMs = nowMs;
    keyLongHandled = false;
    return;
  }

  if (keyPressType == BTN_BOTH && nowType == BTN_BOTH && !keyLongHandled) {
    if (nowMs - keyPressStartMs >= FINISH_LONG_PRESS_MS) {
      keyLongHandled = true;
      if (curlState == STATE_FINISHED) {
        Serial.println("Both keys long press after finish: restart workout");
        restartWorkout();
      } else {
        Serial.println("Both keys long press: finish workout");
        finishWorkout();
      }
      return;
    }
  }

  if (keyPressType != BTN_NONE && nowType == BTN_NONE) {
    unsigned long pressMs = nowMs - keyPressStartMs;
    uint8_t oldType = keyPressType;
    bool handledLong = keyLongHandled;
    keyPressType = BTN_NONE;
    keyLongHandled = false;

    if (nowMs - lastKeyMs < KEY_DEBOUNCE_MS) return;
    lastKeyMs = nowMs;

    // 只有单键短按才调音量；双键操作不调音量。
    // 结束训练后，双键短按可以重新开始下一组。
    if (!handledLong && pressMs < FINISH_LONG_PRESS_MS && oldType == BTN_UP_ONLY) {
      adjustVolume(true);
    } else if (!handledLong && pressMs < FINISH_LONG_PRESS_MS && oldType == BTN_DOWN_ONLY) {
      adjustVolume(false);
    } else if (!handledLong && pressMs < FINISH_LONG_PRESS_MS && oldType == BTN_BOTH && curlState == STATE_FINISHED) {
      Serial.println("Both keys short press after finish: restart workout");
      restartWorkout();
    }
  }
}

// =====================================================
// 喇叭提示音
// =====================================================
void setupSpeakerTone() {
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = TONE_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config = {
    .bck_io_num = SPK_BCLK,
    .ws_io_num = SPK_WS,
    .data_out_num = SPK_DOUT,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  esp_err_t err = i2s_driver_install(I2S_SPK_PORT, &i2s_config, 0, NULL);
  if (err != ESP_OK) {
    Serial.print("Speaker i2s install failed: ");
    Serial.println(err);
    return;
  }

  err = i2s_set_pin(I2S_SPK_PORT, &pin_config);
  if (err != ESP_OK) {
    Serial.print("Speaker i2s pin failed: ");
    Serial.println(err);
    return;
  }

  i2s_zero_dma_buffer(I2S_SPK_PORT);
  Serial.println("Speaker I2S tone init OK");
}

void playTone(float freq, int durationMs, float volume) {
  int samples = TONE_SAMPLE_RATE * durationMs / 1000;
  int16_t buffer[256];
  float phase = 0.0f;
  float phaseStep = 2.0f * PI * freq / TONE_SAMPLE_RATE;
  int samplesLeft = samples;
  float finalVolume = volume * getVolumeGain();

  while (samplesLeft > 0) {
    int n = min(samplesLeft, 256);

    for (int i = 0; i < n; i++) {
      float s = sinf(phase);
      buffer[i] = (int16_t)(s * 32767.0f * finalVolume);
      phase += phaseStep;
      if (phase > 2.0f * PI) phase -= 2.0f * PI;
    }

    size_t bytesWritten = 0;
    i2s_write(I2S_SPK_PORT, buffer, n * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    samplesLeft -= n;
  }
}

void playSilence(int durationMs) {
  int samples = TONE_SAMPLE_RATE * durationMs / 1000;
  int16_t buffer[256] = {0};
  int samplesLeft = samples;

  while (samplesLeft > 0) {
    int n = min(samplesLeft, 256);
    size_t bytesWritten = 0;
    i2s_write(I2S_SPK_PORT, buffer, n * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    samplesLeft -= n;
  }
}

const char* voiceEventText(uint8_t eventId) {
  switch (eventId) {
    case VOICE_BOOT: return "系统启动";
    case VOICE_KEEP_STILL: return "请保持哑铃静止，正在校准";
    case VOICE_ONLINE: return "网络已连接，进入在线训练模式";
    case VOICE_OFFLINE: return "网络未连接，进入离线本地模式";
    case VOICE_START_TRAIN: return "开始训练";
    case VOICE_NETWORK_LOST: return "网络连接异常，已切换本地模式";
    case VOICE_NETWORK_RESTORED: return "网络已恢复，已切换在线模式";
    case VOICE_REP_VALID: return "动作有效，仅蜂鸣提示";
    case VOICE_ERROR_RANGE: return "动作幅度不足";
    case VOICE_ERROR_FAST: return "下放过快，请控制速度";
    case VOICE_ERROR_SHAKE: return "动作不稳定，请减少晃动";
    case VOICE_ERROR_SIDE: return "左右偏移过大，请保持轨迹稳定";
    case VOICE_FINISH: return "训练结束";
    case VOICE_VOLUME_UP: return "音量加";
    case VOICE_VOLUME_DOWN: return "音量减";
    case VOICE_TRAINING_SUMMARY: return "正在播放语音反馈";
    case VOICE_SELECT_EXERCISE: return "请选择训练项目，可以说智能哑铃哑铃弯举、智能哑铃侧平举、智能哑铃前平举";
    case VOICE_WAKE_READY: return "我在，请说指令";
    default: return "";
  }
}

const char* voiceEventFile(uint8_t eventId) {
  switch (eventId) {
    case VOICE_BOOT: return "/voice/start.wav";
    case VOICE_KEEP_STILL: return "/voice/keep_still.wav";
    case VOICE_ONLINE: return "/voice/online.wav";
    case VOICE_OFFLINE: return "/voice/offline.wav";
    case VOICE_START_TRAIN: return "/voice/start_train.wav";
    case VOICE_NETWORK_LOST: return "/voice/network_lost.wav";
    case VOICE_NETWORK_RESTORED: return "/voice/network_recover.wav";
    case VOICE_REP_VALID: return NULL;  // 正确动作只滴一声，不播放 valid.wav
    case VOICE_ERROR_RANGE: return "/voice/range_low.wav";
    case VOICE_ERROR_FAST: return "/voice/too_fast.wav";
    case VOICE_ERROR_SHAKE: return "/voice/unstable.wav";
    case VOICE_ERROR_SIDE: return "/voice/side.wav";
    case VOICE_FINISH: return "/voice/finish.wav";
    case VOICE_VOLUME_UP: return "/voice/volume_up.wav";
    case VOICE_VOLUME_DOWN: return "/voice/volume_down.wav";
    case VOICE_TRAINING_SUMMARY: return NULL;
    case VOICE_SELECT_EXERCISE: return "/voice/select_exercise.wav";
    case VOICE_WAKE_READY: return "/voice/wake_ready.wav";
    default: return NULL;
  }
}

bool localVoiceFileAvailable(uint8_t eventId) {
#if USE_LITTLEFS_WAV_VOICE
  if (!littlefsOK) return false;
  const char* path = voiceEventFile(eventId);
  if (path == NULL) return false;
  return LittleFS.exists(path);
#else
  return false;
#endif
}

uint32_t readLE32(File& f) {
  uint8_t b[4];
  if (f.read(b, 4) != 4) return 0;
  return ((uint32_t)b[0]) | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

uint16_t readLE16(File& f) {
  uint8_t b[2];
  if (f.read(b, 2) != 2) return 0;
  return ((uint16_t)b[0]) | ((uint16_t)b[1] << 8);
}

bool readFourCC(File& f, char out[5]) {
  if (f.read((uint8_t*)out, 4) != 4) return false;
  out[4] = '\0';
  return true;
}

void skipBytes(File& f, uint32_t n) {
  if (n == 0) return;
  uint32_t target = f.position() + n;
  if (target > f.size()) target = f.size();
  f.seek(target);
}

bool playLittleFSWavVoice(uint8_t eventId) {
#if USE_LITTLEFS_WAV_VOICE
  if (!littlefsOK) return false;

  const char* path = voiceEventFile(eventId);
  if (path == NULL) return false;
  if (!LittleFS.exists(path)) {
    Serial.print("[VOICE] WAV missing: ");
    Serial.println(path);
    return false;
  }

  File f = LittleFS.open(path, "r");
  if (!f) {
    Serial.print("[VOICE] WAV open failed: ");
    Serial.println(path);
    return false;
  }

  char id[5];
  if (!readFourCC(f, id) || strcmp(id, "RIFF") != 0) { f.close(); return false; }
  readLE32(f);  // RIFF size
  if (!readFourCC(f, id) || strcmp(id, "WAVE") != 0) { f.close(); return false; }

  bool hasFmt = false;
  bool hasData = false;
  uint16_t audioFormat = 0;
  uint16_t channels = 0;
  uint32_t sampleRate = 0;
  uint16_t bitsPerSample = 0;
  uint32_t dataStart = 0;
  uint32_t dataSize = 0;

  while (f.available() >= 8) {
    if (!readFourCC(f, id)) break;
    uint32_t chunkSize = readLE32(f);
    uint32_t chunkStart = f.position();

    if (strcmp(id, "fmt ") == 0) {
      audioFormat = readLE16(f);
      channels = readLE16(f);
      sampleRate = readLE32(f);
      readLE32(f); // byteRate
      readLE16(f); // blockAlign
      bitsPerSample = readLE16(f);
      hasFmt = true;
    } else if (strcmp(id, "data") == 0) {
      dataStart = f.position();
      dataSize = chunkSize;
      hasData = true;
      break;
    }

    f.seek(chunkStart + chunkSize + (chunkSize & 1));
  }

  if (!hasFmt || !hasData || audioFormat != 1 || channels != 1 || sampleRate != 16000 || bitsPerSample != 16) {
    Serial.print("[VOICE] WAV format not supported: ");
    Serial.println(path);
    Serial.print("fmt="); Serial.print(audioFormat);
    Serial.print(" ch="); Serial.print(channels);
    Serial.print(" sr="); Serial.print(sampleRate);
    Serial.print(" bits="); Serial.println(bitsPerSample);
    f.close();
    return false;
  }

  f.seek(dataStart);
  uint8_t raw[512];
  int16_t samples[256];
  uint32_t left = dataSize;
  float gain = getVolumeGain();

  while (left > 0 && f.available()) {
    uint32_t toRead = left > sizeof(raw) ? sizeof(raw) : left;
    if (toRead & 1) toRead--;
    int n = f.read(raw, toRead);
    if (n <= 0) break;

    int count = n / 2;
    for (int i = 0; i < count; i++) {
      int16_t s = (int16_t)((uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8));
      int32_t v = (int32_t)(s * gain);
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      samples[i] = (int16_t)v;
    }

    size_t bytesWritten = 0;
    i2s_write(I2S_SPK_PORT, samples, count * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    left -= n;
    taskYIELD();
  }

  f.close();
  return true;
#else
  return false;
#endif
}


bool readExactStream(Stream& s, uint8_t* buf, size_t len, uint32_t timeoutMs = 15000) {
  size_t got = 0;
  unsigned long start = millis();
  while (got < len) {
    int avail = s.available();
    if (avail > 0) {
      int n = s.readBytes(buf + got, len - got);
      if (n > 0) {
        got += n;
        start = millis();
      }
    } else {
      if (millis() - start > timeoutMs) return false;
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  return true;
}

bool readFourCCStream(Stream& s, char out[5]) {
  if (!readExactStream(s, (uint8_t*)out, 4)) return false;
  out[4] = '\0';
  return true;
}

uint16_t readLE16Stream(Stream& s) {
  uint8_t b[2];
  if (!readExactStream(s, b, 2)) return 0;
  return ((uint16_t)b[0]) | ((uint16_t)b[1] << 8);
}

uint32_t readLE32Stream(Stream& s) {
  uint8_t b[4];
  if (!readExactStream(s, b, 4)) return 0;
  return ((uint32_t)b[0]) | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

bool skipStreamBytes(Stream& s, uint32_t n) {
  uint8_t tmp[128];
  while (n > 0) {
    uint32_t chunk = n > sizeof(tmp) ? sizeof(tmp) : n;
    if (!readExactStream(s, tmp, chunk)) return false;
    n -= chunk;
  }
  return true;
}

bool playHttpWavFromUrl(const char* urlPath) {
#if ONLINE_CLOUD_MODE
  if (urlPath == NULL || urlPath[0] == '\0') return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  String url = String(urlPath);
  if (url.startsWith("/")) {
    url = String(SERVER) + url;
  }

  Serial.print("[VOICE] GET ");
  Serial.println(url);

  HTTPClient http;
  http.begin(url);
  http.setTimeout(20000);
  http.setReuse(false);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.print("[VOICE] HTTP failed: ");
    Serial.println(code);
    http.end();
    updateServerHealth(code);
    return false;
  }

  updateServerHealth(code);
  WiFiClient* stream = http.getStreamPtr();
  stream->setTimeout(20000);

  char id[5];
  if (!readFourCCStream(*stream, id) || strcmp(id, "RIFF") != 0) { http.end(); return false; }
  readLE32Stream(*stream);  // RIFF size
  if (!readFourCCStream(*stream, id) || strcmp(id, "WAVE") != 0) { http.end(); return false; }

  bool hasFmt = false;
  bool hasData = false;
  uint16_t audioFormat = 0;
  uint16_t channels = 0;
  uint32_t sampleRate = 0;
  uint16_t bitsPerSample = 0;
  uint32_t dataSize = 0;

  while (true) {
    if (!readFourCCStream(*stream, id)) break;
    uint32_t chunkSize = readLE32Stream(*stream);

    if (strcmp(id, "fmt ") == 0) {
      audioFormat = readLE16Stream(*stream);
      channels = readLE16Stream(*stream);
      sampleRate = readLE32Stream(*stream);
      readLE32Stream(*stream); // byteRate
      readLE16Stream(*stream); // blockAlign
      bitsPerSample = readLE16Stream(*stream);
      hasFmt = true;
      if (chunkSize > 16) {
        if (!skipStreamBytes(*stream, chunkSize - 16)) { http.end(); return false; }
      }
      if (chunkSize & 1) skipStreamBytes(*stream, 1);
    } else if (strcmp(id, "data") == 0) {
      dataSize = chunkSize;
      hasData = true;
      break;
    } else {
      if (!skipStreamBytes(*stream, chunkSize + (chunkSize & 1))) { http.end(); return false; }
    }
  }

  if (!hasFmt || !hasData || audioFormat != 1 || channels != 1 || sampleRate != 16000 || bitsPerSample != 16) {
    Serial.print("[VOICE] WAV format not supported. fmt="); Serial.print(audioFormat);
    Serial.print(" ch="); Serial.print(channels);
    Serial.print(" sr="); Serial.print(sampleRate);
    Serial.print(" bits="); Serial.println(bitsPerSample);
    http.end();
    return false;
  }

  uint8_t raw[512];
  int16_t samples[256];
  uint32_t left = dataSize;
  float gain = getVolumeGain();

  while (left > 0) {
    uint32_t toRead = left > sizeof(raw) ? sizeof(raw) : left;
    if (toRead & 1) toRead--;
    if (toRead == 0) break;

    if (!readExactStream(*stream, raw, toRead, 20000)) break;
    int count = toRead / 2;
    for (int i = 0; i < count; i++) {
      int16_t sample = (int16_t)((uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8));
      int32_t v = (int32_t)(sample * gain);
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      samples[i] = (int16_t)v;
    }

    size_t bytesWritten = 0;
    i2s_write(I2S_SPK_PORT, samples, count * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    left -= toRead;
    taskYIELD();
  }

  http.end();
  playSilence(80);
  return true;
#else
  return false;
#endif
}

bool playPendingTrainingSummaryVoice() {
  char url[192];
  strncpy(url, pendingTrainingAudioUrl, sizeof(url) - 1);
  url[sizeof(url) - 1] = '\0';
  if (url[0] == '\0') return false;
  return playHttpWavFromUrl(url);
}

void playStartupBeep() {
  playTone(900, 100, 0.25f);
  playSilence(50);
  playTone(1300, 100, 0.25f);
}

void playRepBeep() {
  playTone(1200, 50, 0.18f);
}

void playBadRepBeep() {
  playTone(450, 60, 0.18f);
}

void playFinishBeep() {
  playTone(900, 70, 0.20f);
  playSilence(40);
  playTone(1200, 70, 0.20f);
  playSilence(40);
  playTone(1500, 100, 0.20f);
}

void playVoiceEventPattern(uint8_t eventId) {
  // 播放本机语音时临时关闭麦克风触发，避免把自己的喇叭声当成语音指令。
  micMuteUntilMs = millis() + 8000;

  Serial.print("[VOICE] ");
  Serial.println(voiceEventText(eventId));

  if (eventId == VOICE_TRAINING_SUMMARY) {
    if (playPendingTrainingSummaryVoice()) {
      playSilence(40);
      // 后端回复语音播完后，只短暂关闭麦克风，避免把自己的喇叭声录进去；
      // 不再固定静音 8 秒，否则“智能哑铃 → 我在 → 弯举”的二段式指令会被挡住。
      micMuteUntilMs = millis() + 600;
      return;
    }
    playTone(520, 120, 0.20f);
    playSilence(60);
    playTone(900, 120, 0.20f);
    micMuteUntilMs = millis() + 600;
    return;
  }

  // 正确动作不再播放中文 WAV，固定只滴一声；错误动作才会优先播放中文语音纠正。
  if (eventId == VOICE_REP_VALID) {
    playRepBeep();
    playSilence(20);
    return;
  }

  if (playLittleFSWavVoice(eventId)) {
    playSilence(40);
    if (eventId == VOICE_WAKE_READY) {
      voiceFollowupUntilMs = millis() + VOICE_FOLLOWUP_WINDOW_MS;
      micMuteUntilMs = millis() + 300;
      Serial.print("[VOICE CMD] ready prompt done, follow-up window extended: ");
      Serial.print(VOICE_FOLLOWUP_WINDOW_MS);
      Serial.println("ms");
    }
    return;
  }

  // 如果没有上传 WAV 文件，或者 LittleFS 未挂载，则自动退回提示音。
  switch (eventId) {
    case VOICE_BOOT:
      playStartupBeep();
      break;
    case VOICE_KEEP_STILL:
      playTone(700, 80, 0.18f); playSilence(80); playTone(700, 80, 0.18f);
      break;
    case VOICE_ONLINE:
      playTone(900, 80, 0.20f); playSilence(50); playTone(1250, 120, 0.20f);
      break;
    case VOICE_OFFLINE:
      playTone(520, 120, 0.20f); playSilence(60); playTone(520, 120, 0.20f);
      break;
    case VOICE_START_TRAIN:
      playTone(1000, 70, 0.20f); playSilence(45); playTone(1400, 90, 0.20f);
      break;
    case VOICE_SELECT_EXERCISE:
      playTone(900, 90, 0.18f); playSilence(60); playTone(1150, 90, 0.18f); playSilence(60); playTone(1400, 120, 0.18f);
      break;
    case VOICE_WAKE_READY:
      playTone(1200, 70, 0.18f); playSilence(45); playTone(1500, 90, 0.18f);
      break;
    case VOICE_NETWORK_LOST:
      playTone(600, 120, 0.20f); playSilence(70); playTone(430, 160, 0.20f);
      break;
    case VOICE_NETWORK_RESTORED:
      playTone(780, 80, 0.20f); playSilence(45); playTone(1180, 80, 0.20f); playSilence(45); playTone(1500, 100, 0.20f);
      break;
    case VOICE_REP_VALID:
      playRepBeep();
      break;
    case VOICE_ERROR_RANGE:
      playTone(480, 100, 0.20f); playSilence(60); playTone(480, 100, 0.20f);
      break;
    case VOICE_ERROR_FAST:
      playTone(760, 70, 0.20f); playSilence(50); playTone(420, 150, 0.20f);
      break;
    case VOICE_ERROR_SHAKE:
      playTone(520, 70, 0.20f); playSilence(45); playTone(520, 70, 0.20f); playSilence(45); playTone(380, 140, 0.20f);
      break;
    case VOICE_ERROR_SIDE:
      playTone(650, 90, 0.20f); playSilence(45); playTone(520, 90, 0.20f); playSilence(45); playTone(420, 130, 0.20f);
      break;
    case VOICE_FINISH:
      playFinishBeep();
      break;
    case VOICE_VOLUME_UP:
      playTone(1200, 45, 0.14f);
      break;
    case VOICE_VOLUME_DOWN:
      playTone(800, 45, 0.14f);
      break;
    case VOICE_TRAINING_SUMMARY:
      playTone(520, 120, 0.20f); playSilence(60); playTone(900, 120, 0.20f);
      break;
    default:
      break;
  }
  playSilence(20);
  if (eventId == VOICE_WAKE_READY) {
    voiceFollowupUntilMs = millis() + VOICE_FOLLOWUP_WINDOW_MS;
    micMuteUntilMs = millis() + 300;
    Serial.print("[VOICE CMD] ready prompt done, follow-up window extended: ");
    Serial.print(VOICE_FOLLOWUP_WINDOW_MS);
    Serial.println("ms");
  } else {
    micMuteUntilMs = millis() + 1200;
  }
}

void audioTask(void* pv) {
  uint8_t eventId = 0;
  Serial.println("Audio voice task started");
  while (true) {
    if (xQueueReceive(voiceQueue, &eventId, portMAX_DELAY) == pdTRUE) {
      playVoiceEventPattern(eventId);
    }
  }
}

// =====================================================
// MPU6050 基础函数
// =====================================================
void writeMPU(uint8_t reg, uint8_t data) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(data);
  Wire.endTransmission();
}

uint8_t readMPUByte(uint8_t reg) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(MPU_ADDR, 1);
  if (Wire.available()) return Wire.read();
  return 0xFF;
}

void i2cScan() {
  Serial.println("I2C scanning...");
  int count = 0;
  for (byte address = 1; address < 127; address++) {
    Wire.beginTransmission(address);
    byte error = Wire.endTransmission();
    if (error == 0) {
      Serial.print("Found I2C device at 0x");
      if (address < 16) Serial.print("0");
      Serial.println(address, HEX);
      count++;
    }
  }
  Serial.print("I2C device count: ");
  Serial.println(count);
}

bool initMPU6050() {
  uint8_t who = readMPUByte(MPU_REG_WHO_AM_I);
  Serial.print("MPU WHO_AM_I = 0x");
  Serial.println(who, HEX);

  if (who != 0x68 && who != 0x69) return false;

  writeMPU(MPU_REG_PWR_MGMT_1, 0x00);
  delay(100);
  writeMPU(MPU_REG_SMPLRT_DIV, 0x07);
  writeMPU(MPU_REG_CONFIG, 0x03);
  writeMPU(MPU_REG_GYRO_CONFIG, 0x00);
  writeMPU(MPU_REG_ACCEL_CONFIG, 0x00);
  delay(100);
  return true;
}

void readMPU6050() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(MPU_REG_ACCEL_XOUT_H);
  Wire.endTransmission(false);
  Wire.requestFrom(MPU_ADDR, 14);

  if (Wire.available() == 14) {
    rawAx = (Wire.read() << 8) | Wire.read();
    rawAy = (Wire.read() << 8) | Wire.read();
    rawAz = (Wire.read() << 8) | Wire.read();
    rawTemp = (Wire.read() << 8) | Wire.read();
    rawGx = (Wire.read() << 8) | Wire.read();
    rawGy = (Wire.read() << 8) | Wire.read();
    rawGz = (Wire.read() << 8) | Wire.read();
  }

  ax = rawAx / 16384.0f;
  ay = rawAy / 16384.0f;
  az = rawAz / 16384.0f;
  gx = rawGx / 131.0f - gyroOffsetX;
  gy = rawGy / 131.0f - gyroOffsetY;
  gz = rawGz / 131.0f - gyroOffsetZ;
}

void calibrateGyro() {
  const int samples = 500;
  float sumX = 0, sumY = 0, sumZ = 0;

  Serial.println("Calibrating gyro, keep still...");

  for (int i = 0; i < samples; i++) {
    readMPU6050();
    sumX += rawGx / 131.0f;
    sumY += rawGy / 131.0f;
    sumZ += rawGz / 131.0f;
    delay(3);
  }

  gyroOffsetX = sumX / samples;
  gyroOffsetY = sumY / samples;
  gyroOffsetZ = sumZ / samples;

  Serial.print("Gyro offset X/Y/Z: ");
  Serial.print(gyroOffsetX, 4);
  Serial.print(" / ");
  Serial.print(gyroOffsetY, 4);
  Serial.print(" / ");
  Serial.println(gyroOffsetZ, 4);
}

void updateAngle(float dt) {
  float rollAcc = atan2(ay, az) * 180.0f / PI;
  float pitchAcc = atan2(-ax, sqrt(ay * ay + az * az)) * 180.0f / PI;

  roll = 0.98f * (roll + gx * dt) + 0.02f * rollAcc;
  pitch = 0.98f * (pitch + gy * dt) + 0.02f * pitchAcc;
}

void calibrateBasePose() {
  const int samples = 160;
  float sumRoll = 0.0f;
  float sumPitch = 0.0f;

  Serial.println("Calibrating base pose, hold start pose...");

  for (int i = 0; i < samples; i++) {
    readMPU6050();
    unsigned long nowMicros = micros();
    float dt = (nowMicros - lastMicros) / 1000000.0f;
    lastMicros = nowMicros;
    if (dt <= 0 || dt > 0.2f) dt = 0.01f;
    updateAngle(dt);
    sumRoll += roll;
    sumPitch += pitch;
    delay(8);
  }

  baseRoll = sumRoll / samples;
  basePitch = sumPitch / samples;
  filteredMainAngle = 0.0f;
  filteredSideAngle = 0.0f;
  rawMainAngle = 0.0f;
  rawSideAngle = 0.0f;
  angleFilterReady = true;
  baseReady = true;

  Serial.print("Base roll/pitch = ");
  Serial.print(baseRoll, 2);
  Serial.print(" / ");
  Serial.println(basePitch, 2);
}

// =====================================================
// HTTP / 后端接口：只在 networkTask 里调用，主循环不再被 HTTP 卡住
// =====================================================
bool serverHealthRecent() {
  unsigned long okMs = lastServerSuccessMs;
  return wifiOK && okMs > 0 && (millis() - okMs <= SERVER_ONLINE_HOLD_MS);
}

void updateServerHealth(int code) {
  unsigned long nowMs = millis();
  if (code >= 200 && code < 300) {
    lastServerSuccessMs = nowMs;
    serverSuccessStreak++;
    serverFailStreak = 0;
    httpFailCount = 0;
  } else {
    lastServerFailMs = nowMs;
    serverFailStreak++;
    serverSuccessStreak = 0;
    httpFailCount++;
  }
  // 单次 HTTP 失败不立刻切换离线状态，减少网络抖动带来的状态闪烁。
  serverOK = serverHealthRecent();
}

String postJson(const String& path, const String& json, uint32_t timeoutMs = 500) {
  if (WiFi.status() != WL_CONNECTED) {
    wifiOK = false;
    // WiFi 短暂掉线也不立刻清 serverOK，交给 SERVER_ONLINE_HOLD_MS 统一判定。
    serverOK = serverHealthRecent();
    return "";
  }

  HTTPClient http;
  String url = String(SERVER) + path;
  http.begin(url);
  http.setTimeout(timeoutMs);
  http.setReuse(false);
  http.addHeader("Content-Type", "application/json");

  int code = http.POST(json);
  String payload = http.getString();

  // 实时数据上传频率较高，避免串口打印造成额外延迟
  if (path != "/api/workout/live") {
    Serial.printf("POST %s -> %d\n", path.c_str(), code);
    if (payload.length() > 0) {
      Serial.println(payload);
    }
  }

  http.end();
  updateServerHealth(code);
  return payload;
}

String extractJsonString(const String& payload, const char* field) {
  String keyName = String("\"") + field + "\"";
  int key = payload.indexOf(keyName);
  if (key < 0) return "";
  int colon = payload.indexOf(':', key);
  if (colon < 0) return "";
  int q1 = payload.indexOf('"', colon + 1);
  if (q1 < 0) return "";
  String out = "";
  bool esc = false;
  for (int i = q1 + 1; i < payload.length(); i++) {
    char c = payload.charAt(i);
    if (esc) {
      if (c == '/' || c == '"' || c == '\\') out += c;
      else if (c == 'n') out += '\n';
      else out += c;
      esc = false;
    } else if (c == '\\') {
      esc = true;
    } else if (c == '"') {
      break;
    } else {
      out += c;
    }
  }
  return out;
}

String extractSessionId(const String& payload) {
  return extractJsonString(payload, "session_id");
}

void sendHeartbeatNet() {
  String json = "{";
  json += "\"device_id\":\"dumbbell_001\",";
  json += "\"device_name\":\"ESP32-S3 Smart Dumbbell\",";
  json += "\"battery\":95,";
  json += "\"firmware_version\":\"smart-dumbbell-1.0.0\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\"";
  json += "}";
  postJson("/api/device/heartbeat", json, 500);
}

bool startWorkoutNet(String& sessionId) {
  String json = "{";
  json += "\"device_id\":\"dumbbell_001\",";
  json += "\"exercise\":\"" + String(currentExerciseName) + "\"";
  json += "}";

  String resp = postJson("/api/workout/start", json, 1000);
  String sid = extractSessionId(resp);

  if (sid.length() > 0) {
    sessionId = sid;
    workoutStarted = true;
    Serial.print("Workout sessionId = ");
    Serial.println(sessionId);
    return true;
  }

  workoutStarted = false;
  Serial.println("Start workout failed, no session_id");
  return false;
}

void sendLiveStateNet(const String& sessionId, const LiveSnapshot& s) {
  if (sessionId.length() == 0) return;

  String json = "{";
  json += "\"device_id\":\"dumbbell_001\",";
  json += "\"session_id\":\"" + sessionId + "\",";
  json += "\"exercise\":\"" + String(currentExerciseName) + "\",";
  json += "\"rep_count\":" + String(s.repCount) + ",";
  json += "\"valid_count\":" + String(s.validCount) + ",";
  json += "\"current_angle\":" + String(s.currentAngle, 1) + ",";
  json += "\"speed_state\":\"" + String(s.speedState) + "\",";
  json += "\"range_state\":\"" + String(s.rangeState) + "\",";
  json += "\"stability_score\":" + String(s.stability, 1) + ",";
  json += "\"current_error\":\"" + String(s.currentError) + "\",";
  json += "\"status\":\"" + String(s.status) + "\",";
  json += "\"run_mode\":\"" + String(runModeCode()) + "\",";
  json += "\"mode_text\":\"" + String(runModeText()) + "\"";
  json += "}";

  postJson("/api/workout/live", json, 200);
}

void sendRepRecordNet(const String& sessionId, const RepEvent& r) {
  if (sessionId.length() == 0) return;

  String json = "{";
  json += "\"session_id\":\"" + sessionId + "\",";
  json += "\"rep_index\":" + String(r.repIndex) + ",";
  json += "\"duration\":" + String(r.duration, 2) + ",";
  json += "\"up_time\":" + String(r.upTime, 2) + ",";
  json += "\"down_time\":" + String(r.downTime, 2) + ",";
  json += "\"max_angle\":" + String(r.maxAngle, 1) + ",";
  json += "\"min_angle\":" + String(r.minAngle, 1) + ",";
  json += "\"range_score\":" + String(r.rangeScore, 1) + ",";
  json += "\"speed_score\":" + String(r.speedScore, 1) + ",";
  json += "\"stability_score\":" + String(r.stabilityScore, 1) + ",";
  json += "\"error_type\":\"" + String(r.errorType) + "\"";
  json += "}";

  postJson("/api/workout/rep", json, 1000);
}

void sendFinishNet(const String& sessionId, const FinishSummary& f) {
  if (sessionId.length() == 0) return;

  String json = "{";
  json += "\"device_id\":\"dumbbell_001\",";
  json += "\"session_id\":\"" + sessionId + "\",";
  json += "\"exercise\":\"" + String(currentExerciseName) + "\",";
  json += "\"total_reps\":" + String(f.totalReps) + ",";
  json += "\"valid_reps\":" + String(f.validReps) + ",";
  json += "\"overall_score\":" + String(f.overallScore, 1) + ",";
  json += "\"range_score\":" + String(f.rangeScore, 1) + ",";
  json += "\"speed_score\":" + String(f.speedScore, 1) + ",";
  json += "\"stability_score\":" + String(f.stabilityScore, 1) + ",";
  json += "\"avg_up_time\":" + String(f.avgUpTime, 2) + ",";
  json += "\"avg_down_time\":" + String(f.avgDownTime, 2) + ",";
  json += "\"error_range_not_enough\":" + String(f.errorRangeNotEnough) + ",";
  json += "\"error_down_too_fast\":" + String(f.errorDownTooFast) + ",";
  json += "\"error_shake_too_much\":" + String(f.errorShakeTooMuch) + ",";
  json += "\"main_problem\":\"" + String(f.mainProblem) + "\",";
  json += "\"generate_ai\":true";
  json += "}";

  Serial.println("Network task: finish workout upload...");
  String resp = postJson("/api/workout/finish", json, 60000);
  Serial.println(resp);
  finishUploaded = serverOK;

  String audioUrl = extractJsonString(resp, "ai_audio_url");
  if (serverOK && audioUrl.length() > 0) {
    safeCopy(pendingTrainingAudioUrl, sizeof(pendingTrainingAudioUrl), audioUrl);
    Serial.print("Training summary audio url = ");
    Serial.println(pendingTrainingAudioUrl);
    enqueueVoice(VOICE_TRAINING_SUMMARY, true);
  } else if (serverOK) {
    Serial.println("Training summary audio not available in finish response");
  }
}

void copyLiveSnapshot(LiveSnapshot& dst) {
  portENTER_CRITICAL(&dataMux);
  dst = liveSnapshot;
  portEXIT_CRITICAL(&dataMux);
}

void updateSharedLiveSnapshot() {
  float accMag = accMagValue();
  float gyroMag = gyroMagValue();
  float stability = computeInstantStability(gyroMag, accMag);
  float currentAngle = mainAngleValue();

  LiveSnapshot s;
  s.repCount = repCount;
  s.validCount = validCount;
  s.currentAngle = currentAngle;
  s.roll = roll;
  s.pitch = pitch;
  s.gyroMag = gyroMag;
  s.stability = stability;
  safeCopy(s.speedState, sizeof(s.speedState), speedState);
  safeCopy(s.rangeState, sizeof(s.rangeState), rangeState);
  safeCopy(s.currentError, sizeof(s.currentError), currentError);
  if (!exerciseSelected) safeCopyC(s.status, sizeof(s.status), "selecting");
  else if (curlState == STATE_FINISHED) safeCopyC(s.status, sizeof(s.status), "finished");
  else if (trainingEnabled) safeCopyC(s.status, sizeof(s.status), "training");
  else safeCopyC(s.status, sizeof(s.status), "waiting");
  safeCopyC(s.stateName, sizeof(s.stateName), stateName);

  portENTER_CRITICAL(&dataMux);
  liveSnapshot = s;
  portEXIT_CRITICAL(&dataMux);
}

void networkTask(void* pv) {
#if !ONLINE_CLOUD_MODE
  wifiOK = false;
  serverOK = false;
  workoutStarted = false;
  Serial.println("Offline local mode: network task disabled");
  vTaskDelete(NULL);
#endif

  String sessionId = "";
  unsigned long lastHeartbeat = 0;
  unsigned long lastLiveUpload = 0;
  unsigned long lastStartTry = millis() - START_RETRY_INTERVAL_MS;

  Serial.println("Network task started on core 0");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  while (true) {
    wifiOK = (WiFi.status() == WL_CONNECTED);

    if (!wifiOK) {
      // WiFi 临时断开时保留 sessionId，避免恢复后无法继续在线同步。
      // 不立刻把 serverOK 清零，避免 WiFi 瞬时波动造成在线/离线反复跳变。
      serverOK = serverHealthRecent();
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    serverOK = serverHealthRecent();

    if (sessionId.length() > 0) {
      workoutStarted = true;
    }

    unsigned long now = millis();

    if (!networkSessionResetRequested && workoutSessionNeedsStart && sessionId.length() == 0 && now - lastStartTry >= START_RETRY_INTERVAL_MS) {
      lastStartTry = now;
      sendHeartbeatNet();
      startWorkoutNet(sessionId);
      lastHeartbeat = now;
    }

    if (now - lastHeartbeat >= HEARTBEAT_INTERVAL_MS) {
      lastHeartbeat = now;
      sendHeartbeatNet();
    }

    if (!finishPending && sessionId.length() > 0 && now - lastLiveUpload >= LIVE_UPLOAD_INTERVAL_MS) {
      lastLiveUpload = now;
      LiveSnapshot s;
      copyLiveSnapshot(s);
      sendLiveStateNet(sessionId, s);
    }

    // 每轮最多上传 3 条 rep，避免网络任务被历史队列占太久
    if (repQueue != NULL && sessionId.length() > 0) {
      RepEvent r;
      int sent = 0;
      while (sent < 3 && xQueueReceive(repQueue, &r, 0) == pdTRUE) {
        sendRepRecordNet(sessionId, r);
        sent++;
      }
    }

    if (finishPending && sessionId.length() > 0) {
      FinishSummary f;
      portENTER_CRITICAL(&dataMux);
      f = finishSummary;
      finishPending = false;
      portEXIT_CRITICAL(&dataMux);
      sendFinishNet(sessionId, f);

      // 本组结束后先关闭当前 session，避免结束页继续往旧 session 传 live 数据。
      // 是否开下一组由 workoutSessionNeedsStart 决定；用户按键重新开始后才会重新 start。
      sessionId = "";
      workoutStarted = false;
      lastStartTry = millis() - START_RETRY_INTERVAL_MS;
    }

    if (networkSessionResetRequested) {
      networkSessionResetRequested = false;

      // 如果上一组没有成功创建云端 session，就不要把旧总结误传到新 session。
      if (sessionId.length() == 0 && finishPending) {
        portENTER_CRITICAL(&dataMux);
        finishPending = false;
        portEXIT_CRITICAL(&dataMux);
        Serial.println("Network task: old offline finish summary cleared");
      }

      sessionId = "";
      workoutStarted = false;
      lastStartTry = millis() - START_RETRY_INTERVAL_MS;
      Serial.println("Network task: new workout session requested");
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}


// =====================================================
// INMP441 语音指令：自动拾音 + 后端识别
// =====================================================
bool setupMicInput() {
#if ENABLE_MIC_VOICE_COMMAND
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = MIC_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 512,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config = {
    .bck_io_num = MIC_BCLK,
    .ws_io_num = MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = MIC_SD
  };

  esp_err_t err = i2s_driver_install(I2S_MIC_PORT, &i2s_config, 0, NULL);
  if (err != ESP_OK) {
    Serial.print("Mic i2s install failed: ");
    Serial.println(err);
    return false;
  }

  err = i2s_set_pin(I2S_MIC_PORT, &pin_config);
  if (err != ESP_OK) {
    Serial.print("Mic i2s pin failed: ");
    Serial.println(err);
    return false;
  }

  err = i2s_set_clk(I2S_MIC_PORT, MIC_SAMPLE_RATE, I2S_BITS_PER_SAMPLE_32BIT, I2S_CHANNEL_STEREO);
  if (err != ESP_OK) {
    Serial.print("Mic i2s set clk failed: ");
    Serial.println(err);
    return false;
  }

  i2s_zero_dma_buffer(I2S_MIC_PORT);
  Serial.println("INMP441 mic init OK. Voice command enabled.");
  Serial.println("Wake word: 智能哑铃 (can be changed on web backend)");
  return true;
#else
  return false;
#endif
}

int32_t readMicLevel() {
#if ENABLE_MIC_VOICE_COMMAND
  static int32_t micSamples[MIC_READ_SAMPLES];
  size_t bytesRead = 0;
  esp_err_t err = i2s_read(I2S_MIC_PORT, micSamples, sizeof(micSamples), &bytesRead, pdMS_TO_TICKS(120));
  if (err != ESP_OK || bytesRead == 0) return 0;

  int sampleNum = bytesRead / sizeof(int32_t);
  int64_t sumAbs = 0;
  int count = 0;

  for (int i = 0; i < sampleNum; i += 2) {
    // CH0 有效；右移 8 位得到与测试程序一致的幅度数值。
    int32_t s = micSamples[i] >> 8;
    sumAbs += abs(s);
    count++;
  }
  return count > 0 ? (int32_t)(sumAbs / count) : 0;
#else
  return 0;
#endif
}

void writeWavHeader(uint8_t* wav, uint32_t pcmBytes) {
  uint32_t riffSize = 36 + pcmBytes;
  uint32_t sampleRate = MIC_SAMPLE_RATE;
  uint16_t channels = 1;
  uint16_t bitsPerSample = 16;
  uint32_t byteRate = sampleRate * channels * bitsPerSample / 8;
  uint16_t blockAlign = channels * bitsPerSample / 8;

  memcpy(wav + 0, "RIFF", 4);
  wav[4] = riffSize & 0xff; wav[5] = (riffSize >> 8) & 0xff; wav[6] = (riffSize >> 16) & 0xff; wav[7] = (riffSize >> 24) & 0xff;
  memcpy(wav + 8, "WAVE", 4);
  memcpy(wav + 12, "fmt ", 4);
  wav[16] = 16; wav[17] = 0; wav[18] = 0; wav[19] = 0;
  wav[20] = 1; wav[21] = 0;
  wav[22] = channels & 0xff; wav[23] = (channels >> 8) & 0xff;
  wav[24] = sampleRate & 0xff; wav[25] = (sampleRate >> 8) & 0xff; wav[26] = (sampleRate >> 16) & 0xff; wav[27] = (sampleRate >> 24) & 0xff;
  wav[28] = byteRate & 0xff; wav[29] = (byteRate >> 8) & 0xff; wav[30] = (byteRate >> 16) & 0xff; wav[31] = (byteRate >> 24) & 0xff;
  wav[32] = blockAlign & 0xff; wav[33] = (blockAlign >> 8) & 0xff;
  wav[34] = bitsPerSample & 0xff; wav[35] = (bitsPerSample >> 8) & 0xff;
  memcpy(wav + 36, "data", 4);
  wav[40] = pcmBytes & 0xff; wav[41] = (pcmBytes >> 8) & 0xff; wav[42] = (pcmBytes >> 16) & 0xff; wav[43] = (pcmBytes >> 24) & 0xff;
}

bool recordMicWav(uint8_t** outWav, size_t* outLen) {
#if ENABLE_MIC_VOICE_COMMAND
  const uint32_t maxSamples = (MIC_SAMPLE_RATE * VOICE_RECORD_MAX_MS) / 1000;
  const uint32_t maxPcmBytes = maxSamples * 2;
  const size_t maxWavLen = 44 + maxPcmBytes;

  uint8_t* wav = (uint8_t*)malloc(maxWavLen);
  if (!wav) {
    Serial.println("Voice record malloc failed");
    return false;
  }

  int32_t rawBuf[MIC_READ_SAMPLES];
  uint32_t writtenSamples = 0;
  unsigned long startMs = millis();
  unsigned long lastVoiceMs = millis();
  int32_t maxLevel = 0;

  Serial.print("[VOICE CMD] recording with VAD, max=");
  Serial.print(VOICE_RECORD_MAX_MS);
  Serial.print("ms, silence=");
  Serial.print(VOICE_RECORD_SILENCE_MS);
  Serial.println("ms...");

  while (writtenSamples < maxSamples && (millis() - startMs) < (VOICE_RECORD_MAX_MS + 500)) {
    size_t bytesRead = 0;
    esp_err_t err = i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, pdMS_TO_TICKS(120));
    if (err != ESP_OK || bytesRead == 0) {
      vTaskDelay(pdMS_TO_TICKS(3));
      continue;
    }

    int sampleNum = bytesRead / sizeof(int32_t);
    int64_t sumAbs = 0;
    int levelCount = 0;

    for (int i = 0; i < sampleNum && writtenSamples < maxSamples; i += 2) {
      int32_t raw = rawBuf[i];        // CH0

      // 用于 VAD 的幅度，和麦克风测试程序保持一致。
      int32_t vadS = raw >> 8;
      sumAbs += abs(vadS);
      levelCount++;

      // 写入 16kHz/16bit/mono PCM WAV。
      int32_t s32 = raw >> 16;
      s32 *= MIC_PCM_GAIN;
      if (s32 > 32767) s32 = 32767;
      if (s32 < -32768) s32 = -32768;
      int16_t s16 = (int16_t)s32;
      uint32_t p = 44 + writtenSamples * 2;
      wav[p] = s16 & 0xff;
      wav[p + 1] = (s16 >> 8) & 0xff;
      writtenSamples++;
    }

    int32_t chunkLevel = levelCount > 0 ? (int32_t)(sumAbs / levelCount) : 0;
    if (chunkLevel > maxLevel) maxLevel = chunkLevel;

    unsigned long now = millis();
    if (chunkLevel > VOICE_RECORD_SILENCE_THRESHOLD) {
      lastVoiceMs = now;
    }

    // 录够最短时长后，如果连续一段时间低于静音阈值，就认为用户说完了，立即上传。
    if ((now - startMs) >= VOICE_RECORD_MIN_MS && (now - lastVoiceMs) >= VOICE_RECORD_SILENCE_MS) {
      Serial.print("[VOICE CMD] VAD stop: silence ");
      Serial.print(now - lastVoiceMs);
      Serial.println("ms");
      break;
    }

    taskYIELD();
  }

  uint32_t pcmBytes = writtenSamples * 2;
  if (pcmBytes < 1600) {  // 小于 50ms 基本无意义，直接丢弃。
    Serial.println("[VOICE CMD] record too short, drop");
    free(wav);
    return false;
  }

  writeWavHeader(wav, pcmBytes);
  *outWav = wav;
  *outLen = 44 + pcmBytes;

  Serial.print("[VOICE CMD] record done: ms≈");
  Serial.print((writtenSamples * 1000UL) / MIC_SAMPLE_RATE);
  Serial.print(" bytes=");
  Serial.print(*outLen);
  Serial.print(" maxLevel=");
  Serial.println(maxLevel);
  return true;
#else
  return false;
#endif
}

uint8_t actionCodeFromName(const String& action) {
  if (action == "finish_workout") return VACT_FINISH;
  if (action == "restart_workout") return VACT_RESTART;
  if (action == "start_training") return VACT_START;
  if (action == "volume_up") return VACT_VOL_UP;
  if (action == "volume_down") return VACT_VOL_DN;
  if (action == "select_curl") return VACT_SELECT_CURL;
  if (action == "select_lateral_raise") return VACT_SELECT_SIDE;
  if (action == "select_front_raise") return VACT_SELECT_FRONT;
  if (action == "select_squat") return VACT_SELECT_FRONT;  // 兼容旧后端动作名，旧服务器返回该动作时也启动前平举
  return VACT_NONE;
}

bool uploadVoiceCommandWav(uint8_t* wav, size_t wavLen) {
#if ONLINE_CLOUD_MODE && ENABLE_MIC_VOICE_COMMAND
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[VOICE CMD] WiFi not connected, skip upload");
    return false;
  }

  String url = String(SERVER) + "/api/voice/command_wav";
  HTTPClient http;
  http.begin(url);
  http.setTimeout(15000);
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("X-Device-Id", "dumbbell_001");
  http.addHeader("X-Rep-Count", String(repCount));
  http.addHeader("X-Valid-Count", String(validCount));
  bool followupMode = millis() < voiceFollowupUntilMs;
  http.addHeader("X-Voice-Followup", followupMode ? "1" : "0");

  Serial.print("[VOICE CMD] POST ");
  Serial.print(url);
  Serial.print(" bytes=");
  Serial.print(wavLen);
  Serial.print(" followup=");
  Serial.println(followupMode ? "YES" : "NO");

  int code = http.POST(wav, wavLen);
  String resp = http.getString();
  Serial.print("[VOICE CMD] HTTP ");
  Serial.println(code);
  Serial.println(resp);
  updateServerHealth(code);

  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }

  String action = extractJsonString(resp, "action");
  String audioUrl = extractJsonString(resp, "audio_url");
  String recognized = extractJsonString(resp, "recognized_text");
  String reply = extractJsonString(resp, "reply");
  String sttError = extractJsonString(resp, "stt_error");
  String wakeWord = extractJsonString(resp, "wake_word");

  Serial.print("[VOICE CMD] recognized_text: ");
  Serial.println(recognized.length() ? recognized : "<empty>");
  Serial.print("[VOICE CMD] wake_word: ");
  Serial.println(wakeWord.length() ? wakeWord : "<not detected>");
  Serial.print("[VOICE CMD] action: ");
  Serial.println(action);
  if (sttError.length() > 0) {
    Serial.print("[VOICE CMD] stt_error: ");
    Serial.println(sttError);
  }

  // 二段式语音：只识别到唤醒词时，让设备回复“我在”，并打开跟随窗口。
  // 跟随窗口内下一句可以只说“弯举 / 结束 / 次数 / 音量加”，后端不再强制要求唤醒词。
  if (action == "wake_only") {
    voiceFollowupUntilMs = millis() + VOICE_FOLLOWUP_WINDOW_MS;
    Serial.print("[VOICE CMD] follow-up window ON: ");
    Serial.print(VOICE_FOLLOWUP_WINDOW_MS);
    Serial.println("ms");

    // 唤醒成功后优先播放 LittleFS 本地“我在，请说指令”。
    // 如果 /voice/wake_ready.wav 没上传，就保留后端返回的 audio_url，改走服务器 TTS 播放，避免只打印不说话。
    if (localVoiceFileAvailable(VOICE_WAKE_READY)) {
      enqueueVoice(VOICE_WAKE_READY, true);
      audioUrl = "";
      reply = "";
    } else {
      Serial.println("[VOICE CMD] local wake_ready.wav missing, fallback to server TTS reply");
    }
  } else if (action == "unknown_command") {
    voiceFollowupUntilMs = millis() + VOICE_FOLLOWUP_WINDOW_MS;
    Serial.println("[VOICE CMD] follow-up window keep ON for unclear command");
  } else if (action != "ignored_no_wake") {
    voiceFollowupUntilMs = 0;
  }

  uint8_t act = actionCodeFromName(action);
  if (act != VACT_NONE) {
    pendingVoiceAction = act;
  }

  // 后端语音只用于“我在，请说指令”等需要即时回复的场景。
  // 音量加/减、结束训练等本机动作，由 handlePendingVoiceAction() 播放本地固定语音，
  // 避免被打印成“训练总结”，也避免后端 TTS 延迟导致动作没有及时反馈。
  if (audioUrl.length() > 0) {
    safeCopy(pendingTrainingAudioUrl, sizeof(pendingTrainingAudioUrl), audioUrl);
    enqueueVoice(VOICE_TRAINING_SUMMARY, true);
  } else if (reply.length() > 0) {
    Serial.print("[VOICE CMD] reply: ");
    Serial.println(reply);
  }

  http.end();
  return true;
#else
  return false;
#endif
}

void handlePendingVoiceAction() {
  uint8_t act = pendingVoiceAction;
  if (act == VACT_NONE) return;
  pendingVoiceAction = VACT_NONE;

  switch (act) {
    case VACT_FINISH:
      Serial.println("[VOICE CMD] Execute: finish workout");
      if (curlState != STATE_FINISHED && exerciseSelected && trainingEnabled) {
        finishWorkout();  // finishWorkout 内部会播放“已结束训练”。
      } else {
        // 即使已经结束/当前未训练，也给用户一个明确反馈，避免“识别到了但没反应”。
        enqueueVoice(VOICE_FINISH, true);
      }
      break;
    case VACT_RESTART:
      Serial.println("[VOICE CMD] Execute: restart workout");
      restartWorkout();
      break;
    case VACT_START:
      Serial.println("[VOICE CMD] Execute: start training");
      if (!exerciseSelected) {
        showBootMessage("Select exercise", "Say: intelligent dumbbell");
        enqueueVoice(VOICE_SELECT_EXERCISE, true);
      } else if (curlState == STATE_FINISHED || !trainingEnabled) {
        restartWorkout();
      }
      break;
    case VACT_SELECT_CURL:
      Serial.println("[VOICE CMD] Execute: select curl");
      selectExerciseAndStart(EX_CURL);
      break;
    case VACT_SELECT_SIDE:
      Serial.println("[VOICE CMD] Execute: select lateral raise");
      selectExerciseAndStart(EX_LATERAL_RAISE);
      break;
    case VACT_SELECT_FRONT:
      Serial.println("[VOICE CMD] Execute: select front raise");
      selectExerciseAndStart(EX_FRONT_RAISE);
      break;
    case VACT_VOL_UP:
      if (volumeLevel < 10) volumeLevel++;
      Serial.print("[VOICE CMD] Volume UP, level = ");
      Serial.println(volumeLevel);
      // 语音控制音量也要像按键一样重复播报，确认命令已执行。
      enqueueVoice(VOICE_VOLUME_UP, true);
      break;
    case VACT_VOL_DN:
      if (volumeLevel > 1) volumeLevel--;
      Serial.print("[VOICE CMD] Volume DOWN, level = ");
      Serial.println(volumeLevel);
      // 语音控制音量也要像按键一样重复播报，确认命令已执行。
      enqueueVoice(VOICE_VOLUME_DOWN, true);
      break;
    default:
      break;
  }
}

void voiceCommandTask(void* pv) {
#if !ENABLE_MIC_VOICE_COMMAND
  vTaskDelete(NULL);
#endif

  micReady = setupMicInput();
  if (!micReady) {
    Serial.println("Voice command disabled: mic init failed");
    vTaskDelete(NULL);
  }

  int hitWindows = 0;
  Serial.println("Voice command task started. Say 智能哑铃, then say 弯举/侧举/前平举/结束/音量加/音量减");

  while (true) {
    unsigned long nowMs = millis();

    if (voiceCommandBusy || nowMs < micMuteUntilMs || nowMs - lastVoiceCommandMs < VOICE_COMMAND_COOLDOWN_MS) {
      static unsigned long lastBlockLogMs = 0;
      if (millis() < voiceFollowupUntilMs && millis() - lastBlockLogMs > 1000) {
        lastBlockLogMs = millis();
        Serial.print("[VOICE CMD] follow-up waiting but mic blocked: ");
        if (voiceCommandBusy) Serial.print("busy ");
        if (nowMs < micMuteUntilMs) { Serial.print("mute="); Serial.print(micMuteUntilMs - nowMs); Serial.print("ms "); }
        if (nowMs - lastVoiceCommandMs < VOICE_COMMAND_COOLDOWN_MS) { Serial.print("cooldown="); Serial.print(VOICE_COMMAND_COOLDOWN_MS - (nowMs - lastVoiceCommandMs)); Serial.print("ms "); }
        Serial.println();
      }
      vTaskDelay(pdMS_TO_TICKS(120));
      continue;
    }

#if ONLINE_CLOUD_MODE
    // 语音调试阶段：只要求 WiFi 已连接，不再用 serverHealthRecent() 把录音入口挡住。
    // 这样就算后端地址/端口不对，也能在串口看到 POST 失败码，而不是完全没反应。
    if (WiFi.status() != WL_CONNECTED) {
      hitWindows = 0;
      static unsigned long lastWifiWaitLogMs = 0;
      if (millis() - lastWifiWaitLogMs > 3000) {
        lastWifiWaitLogMs = millis();
        Serial.println("[VOICE CMD] waiting: WiFi not connected");
      }
      vTaskDelay(pdMS_TO_TICKS(800));
      continue;
    }
#endif

    int32_t level = readMicLevel();
    static unsigned long lastMicDebugLogMs = 0;
    if (millis() - lastMicDebugLogMs > MIC_LEVEL_DEBUG_INTERVAL_MS) {
      lastMicDebugLogMs = millis();
      Serial.print("[MIC] level=");
      Serial.print(level);
      Serial.print(" threshold=");
      Serial.print((millis() < voiceFollowupUntilMs) ? VOICE_FOLLOWUP_DETECT_THRESHOLD : VOICE_DETECT_THRESHOLD);
      Serial.print(" WiFi=");
      Serial.print(WiFi.status() == WL_CONNECTED ? "OK" : "NO");
      Serial.print(" serverRecent=");
      Serial.print(serverHealthRecent() ? "OK" : "NO");
      Serial.print(" followup=");
      Serial.println(millis() < voiceFollowupUntilMs ? "ON" : "OFF");
    }

    int32_t activeDetectThreshold = (millis() < voiceFollowupUntilMs) ? VOICE_FOLLOWUP_DETECT_THRESHOLD : VOICE_DETECT_THRESHOLD;
    if (level > activeDetectThreshold) {
      hitWindows++;
    } else if (hitWindows > 0) {
      hitWindows--;
    }

    if (hitWindows >= VOICE_DETECT_WINDOWS) {
      hitWindows = 0;
      voiceCommandBusy = true;
      lastVoiceCommandMs = millis();
      Serial.print("[VOICE CMD] detected, level=");
      Serial.println(level);
      Serial.println("[VOICE CMD] voice detected, start VAD recording now...");

      uint8_t* wav = NULL;
      size_t wavLen = 0;
      if (recordMicWav(&wav, &wavLen)) {
        Serial.println("[VOICE CMD] recognizing...");
        uploadVoiceCommandWav(wav, wavLen);
        free(wav);
      }

      micMuteUntilMs = millis() + 1200;
      voiceCommandBusy = false;
    }

    vTaskDelay(pdMS_TO_TICKS(60));
  }
}

// =====================================================
// 弯举计数状态机
// =====================================================
String buildMainProblem() {
  if (repCount == 0) return "暂无完整动作数据";
  if (errorDownTooFast >= errorRangeNotEnough && errorDownTooFast >= errorShakeTooMuch && errorDownTooFast > 0) return "下放过快，离心阶段控制不足";
  if (errorRangeNotEnough >= errorDownTooFast && errorRangeNotEnough >= errorShakeTooMuch && errorRangeNotEnough > 0) return "动作幅度不足";
  if (errorShakeTooMuch > 0) return "动作抖动或左右偏移明显，稳定性不足";
  return "整体动作较稳定";
}

void resetCurrentRep(unsigned long nowMs, float currentAngle) {
  repStartMs = nowMs;
  topReachMs = 0;
  repMinAngle = currentAngle;
  repMaxAngle = currentAngle;
  repMaxGyro = 0.0f;
  repMaxSideAngle = 0.0f;
  repShakeCount = 0;
  repStabilitySum = 0.0f;
  repStabilitySamples = 0;
  repReachedTop = false;
  topCandidateStartMs = 0;
}

void updateRepStats(float currentAngle, float sideAngle, float gyroMag, float stability, const ExerciseAlgoConfig& cfg) {
  if (currentAngle < repMinAngle) repMinAngle = currentAngle;
  if (currentAngle > repMaxAngle) repMaxAngle = currentAngle;
  if (gyroMag > repMaxGyro) repMaxGyro = gyroMag;
  if (sideAngle > repMaxSideAngle) repMaxSideAngle = sideAngle;
  if (gyroMag > cfg.shakeGyroLimit) repShakeCount++;
  repStabilitySum += stability;
  repStabilitySamples++;
}

void enqueueRepEvent(const RepEvent& event) {
  if (repQueue == NULL) return;
  BaseType_t ok = xQueueSend(repQueue, &event, 0);
  if (ok != pdTRUE) {
    Serial.println("WARN: repQueue full, rep record dropped");
  }
}

void completeRep(bool reachedTop, const ExerciseAlgoConfig& cfg) {
  unsigned long nowMs = millis();
  unsigned long durationMs = nowMs - repStartMs;
  float duration = durationMs / 1000.0f;
  float upTime = 0.0f;
  float downTime = 0.0f;

  if (reachedTop && topReachMs > repStartMs) {
    upTime = (topReachMs - repStartMs) / 1000.0f;
    downTime = (nowMs - topReachMs) / 1000.0f;
  } else {
    upTime = duration;
    downTime = 0.0f;
  }

  float range = repMaxAngle - repMinAngle;

  // 小幅度短抖动直接忽略，不计入次数，也不上报，减少误判
  if (range < cfg.minCountRangeDeg && durationMs < cfg.minRepTimeMs) {
    Serial.print("Ignore tiny motion, range=");
    Serial.print(range, 1);
    Serial.print(", duration=");
    Serial.println(duration, 2);
    currentError = "none";
    return;
  }

  float rangeScore = clampFloat((range / cfg.highEnterAngleDeg) * 100.0f, 0.0f, 100.0f);

  float speedScore = 100.0f;
  bool tooFast = false;
  if (durationMs < cfg.minRepTimeMs) {
    tooFast = true;
    speedScore = min(speedScore, 55.0f);
  }
  if (upTime > 0 && upTime * 1000.0f < cfg.minUpTimeMs) {
    tooFast = true;
    speedScore = min(speedScore, 65.0f);
  }
  if (reachedTop && downTime > 0 && downTime * 1000.0f < cfg.minDownTimeMs) {
    tooFast = true;
    speedScore = min(speedScore, 65.0f);
  }

  float stabilityScore = repStabilitySamples > 0 ? repStabilitySum / repStabilitySamples : 80.0f;
  if (repShakeCount > cfg.shakeCountLimit) {
    stabilityScore = min(stabilityScore, 65.0f);
  }
  if (repMaxSideAngle > cfg.sideBadAngleDeg) {
    stabilityScore = min(stabilityScore, 60.0f);
  } else if (repMaxSideAngle > cfg.sideWarnAngleDeg) {
    stabilityScore = min(stabilityScore, 80.0f);
  }

  String errorType = "none";
  bool valid = true;

  if (!reachedTop || range < cfg.minValidRangeDeg) {
    errorType = "range_not_enough";
    errorRangeNotEnough++;
    valid = false;
  } else if (tooFast) {
    errorType = "down_too_fast";
    errorDownTooFast++;
    valid = false;
  } else if (repMaxSideAngle > cfg.sideBadAngleDeg) {
    errorType = "side_too_much";
    errorShakeTooMuch++;
    valid = false;
  } else if (repShakeCount > cfg.shakeCountLimit || repMaxGyro > cfg.shakeGyroLimit * 1.6f) {
    errorType = "shake_too_much";
    errorShakeTooMuch++;
    valid = false;
  }

  repCount++;
  if (valid) validCount++;

  sumRangeScore += rangeScore;
  sumSpeedScore += speedScore;
  sumStabilityScore += stabilityScore;
  sumUpTime += upTime;
  sumDownTime += downTime;

  setErrorMessage(errorType);
  rangeState = (errorType == "range_not_enough") ? "not_enough" : "normal";
  speedState = (errorType == "down_too_fast") ? "fast" : "normal";

  Serial.println("================ REP COMPLETE ================");
  Serial.print("rep = "); Serial.println(repCount);
  Serial.print("valid = "); Serial.println(valid ? "yes" : "no");
  Serial.print("range = "); Serial.println(range, 1);
  Serial.print("maxSide = "); Serial.println(repMaxSideAngle, 1);
  Serial.print("shakeCount = "); Serial.println(repShakeCount);
  Serial.print("duration = "); Serial.println(duration, 2);
  Serial.print("up/down = "); Serial.print(upTime, 2); Serial.print("/"); Serial.println(downTime, 2);
  Serial.print("error = "); Serial.println(errorType);

  RepEvent ev;
  ev.repIndex = repCount;
  ev.duration = duration;
  ev.upTime = upTime;
  ev.downTime = downTime;
  ev.maxAngle = repMaxAngle;
  ev.minAngle = repMinAngle;
  ev.rangeScore = rangeScore;
  ev.speedScore = speedScore;
  ev.stabilityScore = stabilityScore;
  safeCopy(ev.errorType, sizeof(ev.errorType), errorType);
  enqueueRepEvent(ev);

  if (valid) {
    // 正确动作只蜂鸣提示；错误动作才进入中文语音纠正。
    enqueueVoice(VOICE_REP_VALID);
  } else if (errorType == "range_not_enough") {
    enqueueVoice(VOICE_ERROR_RANGE);
  } else if (errorType == "down_too_fast") {
    enqueueVoice(VOICE_ERROR_FAST);
  } else if (errorType == "side_too_much") {
    enqueueVoice(VOICE_ERROR_SIDE);
  } else {
    enqueueVoice(VOICE_ERROR_SHAKE);
  }
}

void updateMotionCounter(const ExerciseAlgoConfig& cfg) {
  if (!baseReady || curlState == STATE_FINISHED) return;

  unsigned long nowMs = millis();
  float currentAngle = mainAngleValue();
  float sideAngle = sideAngleValue();
  float gyroMag = gyroMagValue();
  float accMag = accMagValue();
  float stability = computeInstantStability(gyroMag, accMag);

  if (nowMs > errorHoldUntilMs) {
    currentError = "none";
  }
  rangeState = "normal";

  if (gyroMag > 140) speedState = "fast";
  else if (gyroMag > 40) speedState = "moving";
  else speedState = "still";

  // 训练中实时提示左右偏移，但不立即计错；真正错误在一次动作结束时统一判断
  if (sideAngle > cfg.sideWarnAngleDeg && nowMs > errorHoldUntilMs) {
    currentError = "side_warn";
  }

  switch (curlState) {
    case STATE_IDLE:
      stateName = "IDLE";
      topCandidateStartMs = 0;
      if (currentAngle > cfg.lowEnterAngleDeg) {
        resetCurrentRep(nowMs, currentAngle);
        updateRepStats(currentAngle, sideAngle, gyroMag, stability, cfg);
        curlState = STATE_UP;
        stateName = "UP";
      }
      break;

    case STATE_UP:
      stateName = "UP";
      updateRepStats(currentAngle, sideAngle, gyroMag, stability, cfg);

      if (currentAngle >= cfg.highEnterAngleDeg) {
        if (topCandidateStartMs == 0) topCandidateStartMs = nowMs;
        if (nowMs - topCandidateStartMs >= cfg.topHoldMs) {
          repReachedTop = true;
          topReachMs = nowMs;
          curlState = STATE_TOP;
          stateName = "TOP";
        }
      } else if (currentAngle < cfg.highExitAngleDeg) {
        topCandidateStartMs = 0;
      }

      // 没到高位就回到底部：可能是幅度不足；但太小太短的抖动会在 completeRep 里忽略
      if (currentAngle < cfg.lowExitAngleDeg && (nowMs - repStartMs) > 300) {
        completeRep(false, cfg);
        curlState = STATE_IDLE;
      }
      break;

    case STATE_TOP:
      stateName = "TOP";
      updateRepStats(currentAngle, sideAngle, gyroMag, stability, cfg);

      if (currentAngle < cfg.highExitAngleDeg) {
        curlState = STATE_DOWN;
        stateName = "DOWN";
      }
      break;

    case STATE_DOWN:
      stateName = "DOWN";
      updateRepStats(currentAngle, sideAngle, gyroMag, stability, cfg);

      if (currentAngle < cfg.lowExitAngleDeg) {
        completeRep(true, cfg);
        curlState = STATE_IDLE;
      }
      break;
  }
}

void updateCurlCounter() {
  updateMotionCounter(CFG_CURL);
}

void updateLateralRaiseCounter() {
  updateMotionCounter(CFG_LATERAL_RAISE);
}

void updateFrontRaiseCounter() {
  updateMotionCounter(CFG_FRONT_RAISE);
}

void updateSelectedExerciseCounter() {
  switch (selectedExercise) {
    case EX_LATERAL_RAISE:
      updateLateralRaiseCounter();
      break;
    case EX_FRONT_RAISE:
      updateFrontRaiseCounter();
      break;
    case EX_CURL:
    default:
      updateCurlCounter();
      break;
  }
}

void finishWorkout() {
  if (!exerciseSelected || !trainingEnabled) {
    Serial.println("Finish ignored: exercise not selected or training not enabled");
    return;
  }
  if (curlState == STATE_FINISHED) return;

  // 长按双键只负责结束本组训练，不再继续计数，也不再触发训练中的网络掉线提示。
  trainingEnabled = false;
  networkLostStartMs = 0;

  // 结束后不自动开启下一组；等用户双键短按/长按重新开始。
  workoutSessionNeedsStart = false;

  curlState = STATE_FINISHED;
  stateName = "FINISH";
  currentError = "finished";
  rangeState = "finished";
  speedState = "finished";

  float avgRangeScore = repCount > 0 ? sumRangeScore / repCount : 0;
  float avgSpeedScore = repCount > 0 ? sumSpeedScore / repCount : 0;
  float avgStabilityScore = repCount > 0 ? sumStabilityScore / repCount : 0;
  float avgUpTime = repCount > 0 ? sumUpTime / repCount : 0;
  float avgDownTime = repCount > 0 ? sumDownTime / repCount : 0;

  float overallScore = 0.35f * avgRangeScore + 0.30f * avgSpeedScore + 0.35f * avgStabilityScore;
  overallScore = clampFloat(overallScore, 0.0f, 100.0f);

  String mainProblem = buildMainProblem();

  FinishSummary f;
  f.totalReps = repCount;
  f.validReps = validCount;
  f.overallScore = overallScore;
  f.rangeScore = avgRangeScore;
  f.speedScore = avgSpeedScore;
  f.stabilityScore = avgStabilityScore;
  f.avgUpTime = avgUpTime;
  f.avgDownTime = avgDownTime;
  f.errorRangeNotEnough = errorRangeNotEnough;
  f.errorDownTooFast = errorDownTooFast;
  f.errorShakeTooMuch = errorShakeTooMuch;
  safeCopy(f.mainProblem, sizeof(f.mainProblem), mainProblem);

  portENTER_CRITICAL(&dataMux);
  finishSummary = f;
  finishPending = true;
  portEXIT_CRITICAL(&dataMux);

  Serial.println("Finish workout requested. Summary queued for network task.");
  enqueueVoice(VOICE_FINISH, true);
}

const char* exerciseNameFromCode(uint8_t ex) {
  switch (ex) {
    case EX_CURL: return "哑铃弯举";
    case EX_LATERAL_RAISE: return "侧平举";
    case EX_FRONT_RAISE: return "前平举";
    default: return "未选择";
  }
}

void selectExerciseAndStart(uint8_t ex) {
  if (ex == EX_NONE) {
    showBootMessage("Select exercise", "curl/side/front");
    enqueueVoice(VOICE_SELECT_EXERCISE, true);
    return;
  }

  selectedExercise = ex;
  exerciseSelected = true;
  safeCopyC(currentExerciseName, sizeof(currentExerciseName), exerciseNameFromCode(ex));

  Serial.print("Exercise selected: ");
  Serial.println(currentExerciseName);
  showBootMessage("Exercise selected", currentExerciseName);
  delay(300);

  restartWorkout();
}

void restartWorkout() {
  if (!exerciseSelected) {
    Serial.println("Restart ignored: no exercise selected");
    trainingEnabled = false;
    workoutSessionNeedsStart = false;
    showBootMessage("Select exercise", "Say:智能哑铃弯举");
    enqueueVoice(VOICE_SELECT_EXERCISE, true);
    return;
  }
  Serial.println("Restart workout requested. Reset counters and start next set.");

  trainingEnabled = false;

  // 新一组需要重新创建云端 session。若上一组总结还在上传，networkTask 会先处理 finish，再创建新 session。
  workoutSessionNeedsStart = true;
  // 第一次选择训练项目时还没有旧 session，不需要先 reset；
  // 训练结束后重新开始才请求 networkTask 关闭旧 session。
  networkSessionResetRequested = (workoutStarted || curlState == STATE_FINISHED || finishPending);
  finishUploaded = false;

  // 清掉上一组还没来得及上传的单次动作队列，避免新旧组 rep 混到同一个 session。
  if (repQueue != NULL) {
    xQueueReset(repQueue);
  }

  repCount = 0;
  validCount = 0;
  errorRangeNotEnough = 0;
  errorDownTooFast = 0;
  errorShakeTooMuch = 0;

  sumRangeScore = 0.0f;
  sumSpeedScore = 0.0f;
  sumStabilityScore = 0.0f;
  sumUpTime = 0.0f;
  sumDownTime = 0.0f;

  repStartMs = 0;
  topReachMs = 0;
  repMinAngle = 999.0f;
  repMaxAngle = 0.0f;
  repMaxGyro = 0.0f;
  repMaxSideAngle = 0.0f;
  repShakeCount = 0;
  repStabilitySum = 0.0f;
  repStabilitySamples = 0;
  repReachedTop = false;
  topCandidateStartMs = 0;
  errorHoldUntilMs = 0;

  curlState = STATE_IDLE;
  stateName = "IDLE";
  currentError = "none";
  rangeState = "normal";
  speedState = "still";

  showBootMessage("Hold start pose", currentExerciseName);
  enqueueVoice(VOICE_KEEP_STILL, true);

  // 选择训练项目之后才开始校准：先校准陀螺仪零偏，再校准当前握持起始姿态。
  // 这样符合“上电先询问项目 -> 选择后校准 -> 开始训练”的演示流程。
  calibrateGyro();
  lastMicros = micros();
  calibrateBasePose();

  trainingEnabled = true;
  updateSharedLiveSnapshot();
  showBootMessage(currentExerciseName, "Start training");
  enqueueVoice(VOICE_START_TRAIN, true);
}

// =====================================================
// OLED 显示
// =====================================================
void showBootMessage(const char* line1, const char* line2 = "") {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("Smart Dumbbell");
  display.setCursor(0, 18);
  display.println(line1);
  display.setCursor(0, 34);
  display.println(line2);
  display.display();
}

void updateOLED() {
  if (!exerciseSelected) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print("Select exercise");
    display.setCursor(0, 16);
    display.print("Say: intelligent");
    display.setCursor(0, 28);
    display.print("dumbbell + curl");
    display.setCursor(0, 40);
    display.print("curl/side/front");
    display.setCursor(0, 54);
    display.print("M:"); display.print(runModeOledShort());
    display.print(" W:"); display.print(wifiOK ? "OK" : "NO");
    display.print(" S:"); display.print(serverOK ? "OK" : "--");
    display.display();
    return;
  }
  float currentAngle = mainAngleValue();
  float gyroMag = gyroMagValue();

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("R:");
  display.print(repCount);
  display.print(" V:");
  display.print(validCount);
  display.print(" ");
  display.print(stateName);

  display.setCursor(0, 12);
  display.print("Ang:");
  display.print(currentAngle, 1);
  display.print(" Side:");
  display.print(sideAngleValue(), 0);

  display.setCursor(0, 24);
  display.print("Gyr:");
  display.print(gyroMag, 0);
  display.print(" Vol:");
  display.print(volumeLevel);

  display.setCursor(0, 36);
  display.print("Err:");
  if (currentError.length() > 16) display.print(currentError.substring(0, 16));
  else display.print(currentError);

  display.setCursor(0, 48);
#if ONLINE_CLOUD_MODE
  display.print("M:");
  display.print(runModeOledShort());
  display.print(" W:");
  display.print(wifiOK ? "OK" : "NO");
  display.print(" S:");
  display.print(serverOK ? "OK" : "--");
#else
  display.print("M:OFF Local");
#endif
  if (curlState == STATE_FINISHED) {
#if ONLINE_CLOUD_MODE
    display.print(finishUploaded ? " UP" : " WAIT");
#else
    display.print(" Done");
#endif
  } else if (!trainingEnabled) {
    display.print(" Wait");
  } else {
    display.print(" Train");
  }

  display.display();
}

void printSerialData() {
  float accMag = accMagValue();
  float gyroMag = gyroMagValue();
  float currentAngle = mainAngleValue();
  float sideAngle = sideAngleValue();

  Serial.print("Angle:");
  Serial.print(currentAngle, 2);
  Serial.print(", Side:");
  Serial.print(sideAngle, 2);
  Serial.print(", RawAng:");
  Serial.print(rawMainAngle, 2);
  Serial.print(", Roll:");
  Serial.print(roll, 2);
  Serial.print(", Pitch:");
  Serial.print(pitch, 2);
  Serial.print(", AccMag:");
  Serial.print(accMag, 2);
  Serial.print(", GyroMag:");
  Serial.print(gyroMag, 2);
  Serial.print(", State:");
  Serial.print(stateName);
  Serial.print(", Ex:");
  Serial.print(currentExerciseName);
  Serial.print(", Rep:");
  Serial.print(repCount);
  Serial.print(", Valid:");
  Serial.print(validCount);
  Serial.print(", Err:");
  Serial.println(currentError);
}

// =====================================================
// 在线 / 离线自动判定
// =====================================================
void waitInitialNetworkDecision() {
#if !ONLINE_CLOUD_MODE
  systemRunMode = MODE_OFFLINE;
  trainingEnabled = false;
  networkLostStartMs = 0;
  showBootMessage("Offline mode", "Prepare select");
  return;
#endif

  systemRunMode = MODE_CONNECTING;
  trainingEnabled = false;
  showBootMessage("Checking network", "Please wait...");

  unsigned long startMs = millis();

  while (millis() - startMs < INITIAL_CONNECT_WAIT_MS) {
    if (wifiOK && serverOK) {
      systemRunMode = MODE_ONLINE;
      trainingEnabled = false;
      networkLostStartMs = 0;
      showBootMessage("Online mode", "Prepare select");
      delay(250);
      return;
    }

    char line1[24];
    char line2[24];
    unsigned long left = (INITIAL_CONNECT_WAIT_MS - (millis() - startMs) + 999) / 1000;
    snprintf(line1, sizeof(line1), "Checking... %lus", left);
    snprintf(line2, sizeof(line2), "W:%s S:%s", wifiOK ? "OK" : "NO", serverOK ? "OK" : "--");
    showBootMessage(line1, line2);
    delay(350);
  }

  systemRunMode = MODE_OFFLINE;
  trainingEnabled = false;
  networkLostStartMs = 0;
  showBootMessage("Offline mode", "Prepare select");
  delay(250);
}

void announceStartupModeAndExerciseSelect() {
  if (systemRunMode == MODE_ONLINE) {
    Serial.println("Startup mode decided: ONLINE. Announce online mode, then select exercise.");
    showBootMessage("Online mode", "Select exercise");
    enqueueVoice(VOICE_ONLINE, true);
  } else {
    Serial.println("Startup mode decided: OFFLINE. Announce offline mode, then select exercise.");
    systemRunMode = MODE_OFFLINE;
    showBootMessage("Offline mode", "Select exercise");
    enqueueVoice(VOICE_OFFLINE, true);
  }

  // 模式提示后再询问训练项目，避免上电时“在线/离线/选择项目”顺序混乱或重复。
  enqueueVoice(VOICE_SELECT_EXERCISE, true);
}

bool canSpeakNetworkVoice() {
  unsigned long nowMs = millis();
  if (nowMs - lastNetworkVoiceMs < NETWORK_VOICE_COOLDOWN_MS) return false;
  lastNetworkVoiceMs = nowMs;
  return true;
}

void monitorRunMode() {
#if !ONLINE_CLOUD_MODE
  systemRunMode = MODE_OFFLINE;
  if (!exerciseSelected) trainingEnabled = false;
  return;
#else
  if (!trainingEnabled) return;

  bool ready = cloudReady();
  unsigned long nowMs = millis();

  if (ready) {
    if (systemRunMode != MODE_ONLINE) {
      systemRunMode = MODE_ONLINE;
      networkLostStartMs = 0;
      if (canSpeakNetworkVoice()) enqueueVoice(VOICE_NETWORK_RESTORED);
    }
    return;
  }

  if (systemRunMode == MODE_ONLINE) {
    if (networkLostStartMs == 0) networkLostStartMs = nowMs;
    if (nowMs - networkLostStartMs >= NETWORK_LOST_CONFIRM_MS) {
      systemRunMode = MODE_RECONNECTING;
      if (canSpeakNetworkVoice()) enqueueVoice(VOICE_NETWORK_LOST);
    }
    return;
  }

  if (systemRunMode == MODE_RECONNECTING) {
    if (networkLostStartMs > 0 && nowMs - networkLostStartMs >= RECONNECT_DISPLAY_MS) {
      systemRunMode = MODE_OFFLINE;
    }
    return;
  }

  // 开机已经判定为离线后，后台仍然继续尝试联网；一旦 cloudReady()，上面的 ready 分支会自动切在线。
#endif
}

// =====================================================
// 初始化
// =====================================================
void setup() {
  Serial.begin(115200);
  delay(1200);

  pinMode(VOL_UP_PIN, INPUT_PULLUP);
  pinMode(VOL_DOWN_PIN, INPUT_PULLUP);

  Serial.println();
  Serial.println("=================================");
  Serial.println("ESP32-S3 Smart Dumbbell 1.0.0 MPU6050");
  Serial.println("Sensor/UI on loop, network on core 0, audio voice task");
  Serial.println("=================================");

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);
  i2cScan();

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("OLED init failed!");
    while (1) delay(1000);
  }

  showBootMessage("OLED OK", "Init MPU6050...");

  if (!initMPU6050()) {
    Serial.println("MPU6050 init failed!");
    showBootMessage("MPU6050 ERROR", "Check I2C 0x68");
    while (1) delay(1000);
  }

  setupSpeakerTone();
#if USE_LITTLEFS_WAV_VOICE
  littlefsOK = LittleFS.begin(false);
  if (littlefsOK) {
    Serial.println("LittleFS mount OK");
  } else {
    Serial.println("LittleFS mount failed. WAV voice will fallback to beeps.");
    Serial.println("Upload data/voice/*.wav by ESP32 LittleFS Data Upload.");
  }
#endif

  voiceQueue = xQueueCreate(18, sizeof(uint8_t));
  if (voiceQueue == NULL) {
    Serial.println("ERROR: voiceQueue create failed");
  } else {
    xTaskCreatePinnedToCore(
      audioTask,
      "audioTask",
      4096,
      NULL,
      1,
      NULL,
      0
    );
  }

  // 上电语音顺序重新整理：不再一上电就播“选择项目”。
  // 先由下面的 waitInitialNetworkDecision() 判定在线/离线，判定完成后再播“在线/离线模式 + 请选择训练项目”。
  showBootMessage("Checking network", "Prepare system");

  repQueue = xQueueCreate(12, sizeof(RepEvent));
  if (repQueue == NULL) {
    Serial.println("ERROR: repQueue create failed");
  }

  updateSharedLiveSnapshot();

#if ONLINE_CLOUD_MODE
  // HTTP/WiFi 任务放到 core 0，避免主 loop 里的 MPU6050 和 OLED 被网络阻塞
  xTaskCreatePinnedToCore(
    networkTask,
    "networkTask",
    12288,
    NULL,
    1,
    NULL,
    0
  );
#else
  Serial.println("ONLINE_CLOUD_MODE = 0, ESP32 will work in offline local mode.");
#endif

  waitInitialNetworkDecision();
  announceStartupModeAndExerciseSelect();

#if ENABLE_MIC_VOICE_COMMAND
  // 麦克风语音指令放到 core 0，主 loop 仍只负责 MPU/OLED/计数。
  // 放在初始在线/离线判定之后启动，避免上电提示音被麦克风误触发。
  xTaskCreatePinnedToCore(
    voiceCommandTask,
    "voiceCommandTask",
    12288,
    NULL,
    1,
    NULL,
    0
  );
#endif

  lastMicros = micros();
}

// =====================================================
// 主循环：只负责传感器、状态机、OLED、按键，不做 HTTP
// =====================================================
void loop() {
  handleButtons();
  handlePendingVoiceAction();

  readMPU6050();

  unsigned long nowMicros = micros();
  float dt = (nowMicros - lastMicros) / 1000000.0f;
  lastMicros = nowMicros;
  if (dt <= 0 || dt > 0.2f) dt = 0.01f;

  updateAngle(dt);
  updateRelativeAngles();

  unsigned long nowMs = millis();
  if (nowMs - lastModeCheckMs >= 300) {
    lastModeCheckMs = nowMs;
    monitorRunMode();
  }

  if (trainingEnabled) {
    updateSelectedExerciseCounter();
  }
  updateSharedLiveSnapshot();


  if (nowMs - lastDisplayMs >= 100) {
    lastDisplayMs = nowMs;
    updateOLED();
  }

#if PRINT_SENSOR_SERIAL
  if (nowMs - lastSerialMs >= 1000) {
    lastSerialMs = nowMs;
    printSerialData();
  }
#endif

  // 给系统一点空闲时间，不影响采样，避免 WDT
  delay(2);
}
