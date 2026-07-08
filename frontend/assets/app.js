const API = '';
let currentPage = 'dashboard';
let trendCache = [];
let liveWs = null;
let liveWsConnected = false;
let liveWsReconnectTimer = null;
let liveWsPingTimer = null;
let demoModeTimer = null;
let demoModeActive = false;

const liveUi = {
  initialized: false,
  targetAngle: 0,
  displayAngle: 0,
  targetStability: 0,
  displayStability: 0,
  lastReceiveMs: 0,
  lastReceiveIntervalMs: 0,
  lastSeq: null,
  missedFrames: 0,
  rafStarted: false,
};

// WebSocket 实时推送：ESP32 上传到后端后，后端立即推给网页。
// 只有 WebSocket 断开时，实时页才回退到 HTTP 轮询。
const LIVE_FALLBACK_POLL_INTERVAL_MS = 800;
const DEVICE_POLL_INTERVAL_MS = 1000;
const CHART_POLL_INTERVAL_MS = 5000;
const inFlightJobs = new Set();

async function runSingle(key, fn) {
  if (inFlightJobs.has(key)) return null;
  inFlightJobs.add(key);
  try {
    return await fn();
  } finally {
    inFlightJobs.delete(key);
  }
}

const titles = {
  dashboard: ['训练总览', '竞赛展示版：突出 ESP32-S3 本体能力、实时纠错和智能私教闭环'],
  live: ['实时训练', 'ESP32-S3 上传当前动作状态，网页实时显示'],
  history: ['训练记录', '查看本次服务器运行期间的训练记录'],
  analytics: ['数据分析', '蓝白亮色图表：评分、错误和有效次数趋势'],
  ai: ['智能私教', '默认只分析本次训练会话或最近完成训练'],
  profile: ['用户画像', '演示模式下作为智能私教参考信息']
};

const errorMap = {
  none: '暂无错误',
  normal: '暂无错误',
  down_too_fast: '下放过快',
  range_not_enough: '幅度不足',
  shake_too_much: '抖动明显',
  side_warn: '左右偏移偏大',
  side_too_much: '左右偏移过大',
  finished: '训练已结束',
  unknown: '未知状态'
};

const speedMap = {
  normal: '正常',
  idle: '等待动作',
  fast: '偏快',
  slow: '偏慢',
  finished: '已结束'
};

const rangeMap = {
  normal: '正常',
  idle: '等待动作',
  low: '幅度偏低',
  good: '幅度达标',
  finished: '已结束'
};

const statusMap = {
  selecting: '等待选择项目',
  waiting: '等待设备',
  training: '训练中',
  finished: '训练结束',
  idle: '空闲',
  summarizing: '训练总结生成中',
  voice_ready: '训练语音已生成',
  demo: '演示中'
};

const exerciseMap = {
  biceps_curl: '哑铃弯举',
  lateral_raise: '侧平举',
  shoulder_press: '哑铃推举',
  front_raise: '前平举',
  '哑铃弯举': '哑铃弯举',
  '侧平举': '侧平举',
  '前平举': '前平举',
  '未选择': '未选择'
};

function $(id) { return document.getElementById(id); }

function showToast(msg) {
  const t = $('toast');
  t.textContent = msg;
  t.classList.remove('hidden');
  setTimeout(() => t.classList.add('hidden'), 2400);
}

async function request(path, options = {}) {
  const res = await fetch(API + path, {
    cache: 'no-store',
    headers: { 'Content-Type': 'application/json', ...(options.headers || {}) },
    ...options
  });
  if (!res.ok) throw new Error(await res.text());
  return res.json();
}

function fmt(v, digits = 0) {
  if (v === null || v === undefined || v === '') return '-';
  const n = Number(v);
  if (Number.isNaN(n)) return v;
  return n.toFixed(digits);
}


function escapeHtml(str) {
  return String(str ?? '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}

function shortTime(s) {
  if (!s) return '-';
  return String(s).replace('T', ' ').slice(0, 19);
}

function textOf(map, key, fallback = '-') {
  if (key === null || key === undefined || key === '') return fallback;
  return map[key] || key;
}

function renderVoiceCommand(v = {}) {
  const textEl = $('voiceCommandText');
  const replyEl = $('voiceCommandReply');
  const wakeEl = $('voiceWakeStatus');
  const actionEl = $('voiceActionText');
  if (!textEl || !replyEl) return;

  const text = (v.recognized_text || '').trim();
  const normText = (v.normalized_text || '').trim();
  const action = v.action || 'none';
  const sttOk = !!v.stt_ok;
  const wakeOk = !!v.wake_ok;
  const engine = v.stt_engine || '';
  const err = v.stt_error || v.audio_error || '';
  const wakeWord = $('wakeWordInput')?.value || '智能哑铃';

  if (!text) {
    textEl.textContent = v.updated_at ? '未识别到文字' : '等待语音输入';
  } else {
    textEl.textContent = text;
  }

  if (wakeEl) {
    if (!v.updated_at) wakeEl.textContent = `等待唤醒词：${wakeWord}`;
    else if (!sttOk && !text) wakeEl.textContent = `语音未转成文字${err ? '：' + err : ''}`;
    else if (wakeOk) wakeEl.textContent = `已唤醒${v.wake_word ? '：' + v.wake_word : ''}`;
    else wakeEl.textContent = `未检测到唤醒词：${wakeWord}`;
  }

  if (actionEl) {
    const actionMap = {
      none: '-',
      ignored_no_wake: '忽略普通声音',
      wake_only: '仅唤醒',
      list_exercises: '列出训练项目',
      select_curl: '选择哑铃弯举',
      select_lateral_raise: '选择侧平举',
      select_front_raise: '选择前平举',
      finish_workout: '结束训练',
      restart_workout: '重新开始',
      start_training: '开始训练',
      volume_up: '音量加',
      volume_down: '音量减',
      report_status: '汇报训练状态',
      unknown_command: '指令不明确'
    };
    actionEl.textContent = actionMap[action] || action;
  }

  const statusParts = [];
  if (engine) statusParts.push(`识别引擎：${engine}`);
  if (normText && normText !== text) statusParts.push(`归一化：${normText}`);
  if (v.updated_at) statusParts.push(`时间：${shortTime(v.updated_at)}`);
  if (v.wav_file) statusParts.push(`录音：${v.wav_file}`);
  if (err && (!text || !wakeOk)) statusParts.push(err);
  const prefix = v.reply || `唤醒前缀：${wakeWord}`;
  if (v.wav_url) {
    replyEl.innerHTML = `${escapeHtml(prefix)} · ${statusParts.map(escapeHtml).join(' · ')} · <a href="${v.wav_url}" target="_blank">试听录音</a>`;
  } else {
    replyEl.textContent = statusParts.length ? `${prefix} · ${statusParts.join(' · ')}` : prefix;
  }
}

async function loadVoiceConfig() {
  try {
    const data = await request('/api/voice/config');
    const cfg = data.config || {};
    const input = $('wakeWordInput');
    const tip = $('wakeWordTip');
    if (input && cfg.wake_word) input.value = cfg.wake_word;
    if (tip) tip.textContent = `建议口令：${cfg.wake_word || '智能哑铃'}，哑铃弯举 / 侧平举 / 前平举 / 结束训练 / 我做了多少次`;
    const replyEl = $('voiceCommandReply');
    if (replyEl && !replyEl.textContent.includes('·')) replyEl.textContent = `唤醒前缀：${cfg.wake_word || '智能哑铃'}`;
  } catch (e) {
    console.warn('load voice config failed', e);
  }
}

async function saveWakeWord() {
  const input = $('wakeWordInput');
  const wake = (input?.value || '').trim() || '智能哑铃';
  const data = await request('/api/voice/config', { method: 'POST', body: JSON.stringify({ wake_word: wake }) });
  const cfg = data.config || {};
  if (input) input.value = cfg.wake_word || wake;
  const tip = $('wakeWordTip');
  if (tip) tip.textContent = `建议口令：${cfg.wake_word || wake}，哑铃弯举 / 侧平举 / 前平举 / 结束训练 / 我做了多少次`;
  showToast(`唤醒词已改为：${cfg.wake_word || wake}`);
}
window.saveWakeWord = saveWakeWord;

function isoToMs(s) {
  if (!s) return 0;
  const t = Date.parse(String(s));
  return Number.isFinite(t) ? t : 0;
}

function setValueSmoothTargets(l = {}) {
  const angle = Number(l.current_angle || 0);
  const stability = Number(l.stability_score || 0);
  if (!liveUi.initialized) {
    liveUi.displayAngle = angle;
    liveUi.displayStability = stability;
    liveUi.initialized = true;
  }
  liveUi.targetAngle = angle;
  liveUi.targetStability = stability;
  if (!liveUi.rafStarted) {
    liveUi.rafStarted = true;
    requestAnimationFrame(animateLiveValues);
  }
}

function animateLiveValues() {
  liveUi.displayAngle += (liveUi.targetAngle - liveUi.displayAngle) * 0.28;
  liveUi.displayStability += (liveUi.targetStability - liveUi.displayStability) * 0.22;

  if (Math.abs(liveUi.targetAngle - liveUi.displayAngle) < 0.05) liveUi.displayAngle = liveUi.targetAngle;
  if (Math.abs(liveUi.targetStability - liveUi.displayStability) < 0.05) liveUi.displayStability = liveUi.targetStability;

  const angleEl = $('liveAngle');
  const stabilityEl = $('liveStability');
  if (angleEl) angleEl.textContent = `${fmt(liveUi.displayAngle, 1)}°`;
  if (stabilityEl) stabilityEl.textContent = fmt(liveUi.displayStability, 0);

  requestAnimationFrame(animateLiveValues);
}

function updateLiveMonitor(l = {}, fromWs = false) {
  const now = Date.now();
  if (liveUi.lastReceiveMs > 0) {
    liveUi.lastReceiveIntervalMs = now - liveUi.lastReceiveMs;
  }
  liveUi.lastReceiveMs = now;

  const seq = Number(l.seq || 0);
  if (seq > 0 && liveUi.lastSeq !== null && seq > liveUi.lastSeq + 1) {
    liveUi.missedFrames += (seq - liveUi.lastSeq - 1);
  }
  if (seq > 0) liveUi.lastSeq = seq;

  const channel = fromWs && liveWsConnected ? 'WebSocket 实时' : 'HTTP 兜底';
  const updatedMs = isoToMs(l.updated_at);
  const latencyMs = updatedMs ? Math.max(0, now - updatedMs) : 0;

  $('liveChannel').textContent = channel;
  $('liveSeq').textContent = seq > 0 ? `#${seq}${liveUi.missedFrames ? ` / 估计漏 ${liveUi.missedFrames}` : ''}` : '-';
  $('liveInterval').textContent = liveUi.lastReceiveIntervalMs ? `${liveUi.lastReceiveIntervalMs} ms` : '-';
  $('liveLatency').textContent = updatedMs ? `${latencyMs} ms` : '-';

  const interval = liveUi.lastReceiveIntervalMs || 0;
  const monitor = document.querySelector('.data-monitor');
  if (monitor) {
    monitor.classList.toggle('lagging', interval > 650 || latencyMs > 900);
  }

  return channel;
}

function flashValue(id) {
  const el = $(id);
  if (!el) return;
  el.classList.remove('value-flash');
  void el.offsetWidth;
  el.classList.add('value-flash');
}

function wsUrl(path) {
  const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
  return `${proto}//${location.host}${path}`;
}

function connectLiveWS() {
  if (liveWs && (liveWs.readyState === WebSocket.OPEN || liveWs.readyState === WebSocket.CONNECTING)) return;
  clearTimeout(liveWsReconnectTimer);

  try {
    liveWs = new WebSocket(wsUrl('/ws/live'));
  } catch (e) {
    liveWsConnected = false;
    liveWsReconnectTimer = setTimeout(connectLiveWS, 1500);
    return;
  }

  liveWs.onopen = () => {
    liveWsConnected = true;
    clearInterval(liveWsPingTimer);
    liveWsPingTimer = setInterval(() => {
      if (liveWs && liveWs.readyState === WebSocket.OPEN) liveWs.send('ping');
    }, 15000);
  };

  liveWs.onmessage = (event) => {
    try {
      handleWsMessage(JSON.parse(event.data));
    } catch (e) {
      console.warn('WS message parse failed', e);
    }
  };

  liveWs.onclose = () => {
    liveWsConnected = false;
    clearInterval(liveWsPingTimer);
    liveWsReconnectTimer = setTimeout(connectLiveWS, 1200);
  };

  liveWs.onerror = () => {
    liveWsConnected = false;
    try { liveWs.close(); } catch (_) {}
  };
}

function handleWsMessage(msg) {
  if (msg.devices) renderDevice(msg.devices);
  if (msg.live) renderLive(msg.live, true);
  if (msg.latest_voice_command) renderVoiceCommand(msg.latest_voice_command);
  if (msg.voice_config) {
    const input = $('wakeWordInput');
    if (input && msg.voice_config.wake_word) input.value = msg.voice_config.wake_word;
  }
  if (msg.system) {
    renderSystem(msg.system);
    if (msg.system.latest_voice_command) renderVoiceCommand(msg.system.latest_voice_command);
  }

  // 结束训练、模拟训练或清空数据后，非实时页面也需要刷新统计/图表。
  if (['finish', 'reset', 'demo_session', 'demo_start', 'demo_stop'].includes(msg.event)) {
    if (currentPage === 'dashboard') runSingle('dashboard', loadDashboard).catch(() => {});
    if (currentPage === 'history') runSingle('history', loadHistory).catch(() => {});
    if (currentPage === 'analytics') runSingle('analytics', loadAnalytics).catch(() => {});
  }
}

function renderDevice(devices = []) {
  const d = devices?.[0];
  const online = !!d && Number(d.online) === 1;
  const modeText = d?.mode_text || (online ? '在线云端模式' : '离线本地模式');

  $('sidebarDot').classList.toggle('online', online);
  $('sidebarStatus').textContent = online
    ? (liveWsConnected ? `${modeText} · 实时连接` : modeText)
    : '离线本地模式';

  $('deviceOnlineText').textContent = online ? '在线' : '离线';
  $('deviceSeen').textContent = online && d?.last_seen
    ? `${modeText} · 心跳：${shortTime(d.last_seen)}`
    : '离线本地模式：ESP32 可本地计数，云端等待连接';

  const liveModeEl = $('liveMode');
  if (liveModeEl) liveModeEl.textContent = modeText;
}

function renderLive(l = {}, fromWs = false) {
  const oldRep = $('liveRep').textContent;
  const oldValid = $('liveValid').textContent;
  const rep = String(l.rep_count ?? 0);
  const valid = String(l.valid_count ?? 0);

  $('liveRep').textContent = rep;
  $('liveValid').textContent = valid;
  if (rep !== oldRep) flashValue('liveRep');
  if (valid !== oldValid) flashValue('liveValid');

  setValueSmoothTargets(l);
  $('liveExercise').textContent = exerciseMap[l.exercise] || l.exercise || '-';
  if ($('liveMode')) {
    $('liveMode').textContent = l.mode_text || (l.run_mode === 'online' ? '在线云端模式' : l.run_mode === 'reconnecting' ? '网络重连中' : l.run_mode === 'connecting' ? '连接判定中' : '离线本地模式');
  }

  const channel = updateLiveMonitor(l, fromWs);
  $('liveUpdated').textContent = l.updated_at ? `更新：${shortTime(l.updated_at)} · ${channel}` : '等待数据';

  $('liveSpeed').textContent = textOf(speedMap, l.speed_state);
  $('liveRange').textContent = textOf(rangeMap, l.range_state);
  $('liveStatus').textContent = textOf(statusMap, l.status, l.status || '-');

  const errText = errorMap[l.current_error] || l.current_error || '暂无错误';
  const box = $('liveErrorBox');
  box.textContent = errText;
  const isDanger = l.current_error === 'shake_too_much' || l.current_error === 'side_too_much';
  const isWarn = l.current_error && !['none', 'normal', 'finished'].includes(l.current_error);
  box.className = 'warning-box ' + (isWarn ? (isDanger ? 'danger' : 'warn') : 'normal');
}

function setPage(page) {
  if (!titles[page]) return;

  // 重复点击当前页面时不要重新请求、不要重新初始化图表。
  // 图表只在尺寸变化或数据变化时重绘，避免页面切换时重复拉伸。
  if (page === currentPage && $(`page-${page}`)?.classList.contains('active-page')) {
    return;
  }

  currentPage = page;
  document.querySelectorAll('.nav-item').forEach(btn => btn.classList.toggle('active', btn.dataset.page === page));
  document.querySelectorAll('.page').forEach(el => el.classList.remove('active-page'));
  $(`page-${page}`).classList.add('active-page');
  $('pageTitle').textContent = titles[page][0];
  $('pageSubtitle').textContent = titles[page][1];

  // 等页面 display:block 后再计算 canvas 宽高，否则隐藏页宽度可能为 0。
  requestAnimationFrame(() => refreshAll(true));
}

document.querySelectorAll('.nav-item').forEach(btn => btn.addEventListener('click', () => setPage(btn.dataset.page)));
$('refreshBtn').addEventListener('click', () => refreshAll(true));
$('demoModeBtn').addEventListener('click', toggleDemoMode);
$('demoLiveBtn').addEventListener('click', async () => {
  await request('/api/demo/live', { method: 'POST' });
  showToast('已生成一条模拟实时数据');
  connectLiveWS();
  refreshAll(true);
});
$('demoSessionBtn').addEventListener('click', async () => {
  showToast('正在生成完整训练报告和 训练语音总结，请稍等');
  await request('/api/demo/generate', { method: 'POST' });
  showToast('完整报告生成完成，训练分析已更新');
  stopDemoTimer(false);
  connectLiveWS();
  refreshAll(true);
});
$('resetDemoBtn').addEventListener('click', async () => {
  if (!confirm('确定清空本次演示训练数据吗？')) return;
  stopDemoTimer(false);
  await request('/api/demo/reset', { method: 'POST' });
  showToast('本次演示数据已清空');
  connectLiveWS();
  refreshAll(true);
});
$('closeModal').addEventListener('click', () => $('detailModal').classList.add('hidden'));
$('sendChatBtn').addEventListener('click', sendChat);
$('chatInput').addEventListener('keydown', (e) => { if (e.key === 'Enter') sendChat(); });
$('profileForm').addEventListener('submit', saveProfile);

function stopDemoTimer(callBackend = true) {
  if (demoModeTimer) clearInterval(demoModeTimer);
  demoModeTimer = null;
  demoModeActive = false;
  const btn = $('demoModeBtn');
  if (btn) {
    btn.textContent = '开启演示模式';
    btn.classList.remove('danger');
    btn.classList.add('primary');
  }
  if (callBackend) request('/api/demo/stop', { method: 'POST' }).catch(() => {});
}

async function toggleDemoMode() {
  if (demoModeActive) {
    stopDemoTimer(true);
    showToast('演示模式已停止');
    refreshAll(true);
    return;
  }

  demoModeActive = true;
  const btn = $('demoModeBtn');
  if (btn) {
    btn.textContent = '停止演示模式';
    btn.classList.remove('primary');
    btn.classList.add('danger');
  }
  await request('/api/demo/start', { method: 'POST' });
  connectLiveWS();
  setPage('live');
  showToast('演示模式已开启：网页将自动模拟实时训练数据');

  demoModeTimer = setInterval(async () => {
    try {
      const data = await request('/api/demo/live', { method: 'POST' });
      const rep = Number(data?.live?.rep_count || 0);
      if (rep >= 12) {
        stopDemoTimer(false);
        showToast('演示实时动作已完成，可点击“生成完整报告”');
      }
    } catch (e) {
      stopDemoTimer(false);
      showToast('演示模式中断，请检查后端');
    }
  }, 650);
}

async function refreshAll(force = false) {
  try {
    if (force) await runSingle('voiceConfig', loadVoiceConfig);
    await runSingle('device', loadDevice);
    if (currentPage === 'dashboard' || force) await runSingle('system', loadSystem);

    // 实时训练页才高频拉取实时状态；其他页面只在手动/切页时拉一次，避免网页和后端过忙。
    if (currentPage === 'live' || force) await runSingle('live', loadLive);

    if (currentPage === 'dashboard') await runSingle('dashboard', loadDashboard);
    if (currentPage === 'history') await runSingle('history', loadHistory);
    if (currentPage === 'analytics') await runSingle('analytics', loadAnalytics);
    if (currentPage === 'profile') await runSingle('profile', loadProfile);
  } catch (e) {
    console.error(e);
    showToast('刷新失败，请检查后端是否运行');
  }
}

async function loadSystem() {
  const data = await request('/api/system/status');
  renderSystem(data);
}

function healthItem(label, ok, detail) {
  return `
    <div class="health-item ${ok ? 'ok' : 'bad'}">
      <span>${label}</span>
      <b>${ok ? '正常' : '待处理'}</b>
      <small>${detail || ''}</small>
    </div>
  `;
}

function renderSystem(data = {}) {
  const box = $('systemHealth');
  if (!box) return;
  const ws = data.websocket || {};
  const dev = data.device || {};
  const ai = data.ai || {};
  const tts = data.tts || {};
  const demo = data.demo || {};
  $('systemTime').textContent = data.time ? shortTime(data.time) : '刚刚';
  box.innerHTML = [
    healthItem('后端服务', true, data.version || '1.0'),
    healthItem('WebSocket', Number(ws.clients || 0) > 0, `${ws.clients || 0} 个网页连接`),
    healthItem('设备/演示', !!dev.ok || !!demo.active, demo.active ? '网页演示模式运行中' : (dev.ok ? 'ESP32 在线' : '等待 ESP32')),
    healthItem('模型配置', !!ai.ok, ai.ok ? ai.model : '未配置 Key 时使用本地模拟回复'),
    healthItem('语音服务', !!tts.ok, `${tts.engine || 'SAPI'} · 语速 ${tts.rate || '-'}`),
    healthItem('语音音频', Number(tts.audio_count || 0) > 0, tts.latest_audio || '等待首次生成')
  ].join('');
}

async function loadDevice() {
  const data = await request('/api/device/status');
  renderDevice(data.devices || []);
}

function renderLatestReport(s) {
  const box = $('latestReport');
  if (!box) return;
  if (!s) {
    $('reportStatus').textContent = '暂无报告';
    box.className = 'report-card-empty';
    box.textContent = '暂无训练报告。可以完成一组训练，或点击“生成完整报告”。';
    return;
  }
  const total = Number(s.total_reps || 0);
  const valid = Number(s.valid_reps || 0);
  const rate = total > 0 ? Math.round(valid * 100 / total) : 0;
  const audioReady = !!s.ai_audio_ready || !!s.ai_audio_url;
  const audioText = audioReady ? '训练语音总结已生成' : (s.ai_audio_error ? '训练语音生成失败' : '等待训练语音');
  $('reportStatus').textContent = audioText;
  box.className = 'report-card';
  box.innerHTML = `
    <div class="report-main">
      <strong>${exerciseMap[s.exercise] || s.exercise || '哑铃弯举'}</strong>
      <span>${shortTime(s.created_at || s.end_time)}</span>
    </div>
    <div class="report-metrics">
      <div><span>完成次数</span><b>${valid}/${total}</b></div>
      <div><span>有效率</span><b>${rate}%</b></div>
      <div><span>综合评分</span><b>${fmt(s.overall_score, 1)}</b></div>
      <div><span>训练语音</span><b>${audioReady ? '已生成' : '待生成'}</b></div>
    </div>
    <p><b>主要问题：</b>${s.main_problem || '暂无明显问题'}</p>
  `;
}

async function loadDashboard() {
  const data = await request('/api/dashboard');
  $('totalSessions').textContent = data.total_sessions;
  $('totalReps').textContent = data.total_reps;
  $('avgScore').textContent = fmt(data.avg_score, 1);
  $('latestCoach').textContent = data.latest?.ai_summary || '本次服务器运行后还没有训练记录。可以点击“生成模拟训练”，或等待 ESP32 上传训练总结。';
  $('latestTime').textContent = data.latest?.created_at ? shortTime(data.latest.created_at) : '暂无记录';
  renderLatestReport(data.latest);
  const errs = data.error_totals || {};
  $('errorSummary').innerHTML = `
    <div class="error-item"><span>幅度不足</span><b>${errs.range_not_enough || 0}</b></div>
    <div class="error-item"><span>下放过快</span><b>${errs.down_too_fast || 0}</b></div>
    <div class="error-item"><span>抖动明显</span><b>${errs.shake_too_much || 0}</b></div>
    <div class="error-item"><span>左右偏移提醒</span><b>${errs.side_warn || 0}</b></div>
    <div class="error-item"><span>左右偏移过大</span><b>${errs.side_too_much || 0}</b></div>
  `;
  const trend = await request('/api/workout/trend?limit=10');
  drawLineChart($('dashboardScoreChart'), trend.items || [], 'overall_score', '综合评分');
}

async function loadLive() {
  const data = await request('/api/workout/live');
  if (data.devices) renderDevice(data.devices || []);
  renderLive(data.live || {}, false);
  if (data.latest_voice_command) renderVoiceCommand(data.latest_voice_command);
}

async function loadHistory() {
  const data = await request('/api/workout/history?limit=50');
  const items = data.items || [];
  if (!items.length) {
    $('historyList').innerHTML = '<p class="tip">暂无训练记录。可以点击右上角“生成模拟训练”。</p>';
    return;
  }
  $('historyList').innerHTML = items.map(s => `
    <div class="history-card">
      <div><span>时间</span><strong>${shortTime(s.created_at)}</strong></div>
      <div><span>动作</span><strong>${exerciseMap[s.exercise] || s.exercise}</strong></div>
      <div><span>次数</span><strong>${s.valid_reps}/${s.total_reps}</strong></div>
      <div><span>评分</span><strong>${fmt(s.overall_score, 1)}</strong></div>
      <div><span>主要问题</span><strong>${s.main_problem || '暂无'}</strong></div>
      <button class="btn ghost" onclick="openDetail('${s.session_id}')">查看详情</button>
    </div>
  `).join('');
}

async function openDetail(sessionId) {
  const data = await request(`/api/workout/session/${sessionId}`);
  const s = data.session;
  const reps = data.reps || [];
  $('detailContent').innerHTML = `
    <div class="detail-grid">
      <div><span>动作类型</span><b>${exerciseMap[s.exercise] || s.exercise}</b></div>
      <div><span>完成次数</span><b>${s.valid_reps}/${s.total_reps}</b></div>
      <div><span>综合评分</span><b>${fmt(s.overall_score, 1)}</b></div>
      <div><span>主要问题</span><b>${s.main_problem || '暂无'}</b></div>
      <div><span>幅度评分</span><b>${fmt(s.range_score, 1)}</b></div>
      <div><span>速度评分</span><b>${fmt(s.speed_score, 1)}</b></div>
      <div><span>稳定性评分</span><b>${fmt(s.stability_score, 1)}</b></div>
      <div><span>平均下放时间</span><b>${fmt(s.avg_down_time, 2)}s</b></div>
    </div>
    <div class="panel" style="box-shadow:none;margin:14px 0;background:#f7fbff">
      <div class="panel-header"><h3>智能私教总结</h3><span>${shortTime(s.created_at)}</span></div>
      <p class="coach-text">${s.ai_summary || '暂无训练总结'}</p>
    </div>
    <table class="table">
      <thead><tr><th>次数</th><th>总时长</th><th>上举</th><th>下放</th><th>最大角度</th><th>评分</th><th>错误</th></tr></thead>
      <tbody>${reps.map(r => `
        <tr>
          <td>第 ${r.rep_index} 次</td>
          <td>${fmt(r.duration, 2)}s</td>
          <td>${fmt(r.up_time, 2)}s</td>
          <td>${fmt(r.down_time, 2)}s</td>
          <td>${fmt(r.max_angle, 1)}°</td>
          <td>${fmt((Number(r.range_score)+Number(r.speed_score)+Number(r.stability_score))/3, 1)}</td>
          <td>${errorMap[r.error_type] || r.error_type}</td>
        </tr>
      `).join('')}</tbody>
    </table>
  `;
  $('detailModal').classList.remove('hidden');
}
window.openDetail = openDetail;

async function loadAnalytics() {
  const data = await request('/api/workout/trend?limit=12');
  trendCache = data.items || [];
  drawLineChart($('scoreChart'), trendCache, 'overall_score', '综合评分');
  drawErrorChart($('errorChart'), trendCache);
  drawLineChart($('validChart'), trendCache, 'valid_reps', '有效次数');
  drawMultiLineChart($('subScoreChart'), trendCache, [
    ['range_score', '幅度'], ['speed_score', '速度'], ['stability_score', '稳定性']
  ]);
}

function setupCanvas(canvas) {
  const dpr = window.devicePixelRatio || 1;
  const box = canvas.closest('.chart-box');

  // 只认 data-chart-height，不再读取 canvas.height。
  // 因为 canvas.height 是内部像素高度，高分屏下会被设成 480/520，不能再拿来当页面显示高度。
  const cssHeight = Number(canvas.dataset.chartHeight) || (canvas.id === 'dashboardScoreChart' ? 240 : 260);

  if (box) {
    box.style.setProperty('--chart-height', cssHeight + 'px');
    box.style.setProperty('height', cssHeight + 'px', 'important');
    box.style.setProperty('min-height', cssHeight + 'px', 'important');
    box.style.setProperty('max-height', cssHeight + 'px', 'important');
  }

  canvas.style.setProperty('width', '100%', 'important');
  canvas.style.setProperty('height', '100%', 'important');
  canvas.style.setProperty('min-height', '100%', 'important');
  canvas.style.setProperty('max-height', '100%', 'important');

  const rect = (box || canvas).getBoundingClientRect();
  const parentWidth = box ? box.clientWidth : (canvas.parentElement ? canvas.parentElement.clientWidth : 0);
  const cssWidth = Math.max(1, Math.floor(rect.width || parentWidth || 600));
  const pixelWidth = Math.max(1, Math.round(cssWidth * dpr));
  const pixelHeight = Math.max(1, Math.round(cssHeight * dpr));

  // 这里改的是 canvas 绘图缓冲区大小，不参与页面布局。
  if (canvas.width !== pixelWidth) canvas.width = pixelWidth;
  if (canvas.height !== pixelHeight) canvas.height = pixelHeight;

  const ctx = canvas.getContext('2d');
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.clearRect(0, 0, canvas.width, canvas.height);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  return { ctx, w: cssWidth, h: cssHeight };
}

function drawGrid(ctx, w, h) {
  ctx.clearRect(0, 0, w, h);
  ctx.strokeStyle = 'rgba(45, 101, 168, 0.12)';
  ctx.lineWidth = 1;
  for (let i = 1; i <= 4; i++) {
    const y = 20 + (h - 50) * i / 5;
    ctx.beginPath(); ctx.moveTo(35, y); ctx.lineTo(w - 16, y); ctx.stroke();
  }
}

function drawEmpty(ctx, w, h) {
  ctx.fillStyle = 'rgba(83,100,124,.75)';
  ctx.font = '14px sans-serif';
  ctx.fillText('暂无数据，点击“生成模拟训练”查看效果', 36, h / 2);
}

function drawLineChart(canvas, items, key, label) {
  const { ctx, w, h } = setupCanvas(canvas);
  drawGrid(ctx, w, h);
  if (!items.length) return drawEmpty(ctx, w, h);
  const vals = items.map(x => Number(x[key] || 0));
  const max = Math.max(100, ...vals, 1);
  const min = 0;
  const left = 38, right = 18, top = 24, bottom = 34;
  const plotW = w - left - right, plotH = h - top - bottom;
  ctx.strokeStyle = 'rgba(27,120,255,.95)';
  ctx.lineWidth = 3;
  ctx.beginPath();
  vals.forEach((v, i) => {
    const x = left + (items.length === 1 ? plotW / 2 : plotW * i / (items.length - 1));
    const y = top + plotH - (v - min) / (max - min) * plotH;
    if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
  });
  ctx.stroke();
  ctx.fillStyle = 'rgba(10,169,216,.95)';
  vals.forEach((v, i) => {
    const x = left + (items.length === 1 ? plotW / 2 : plotW * i / (items.length - 1));
    const y = top + plotH - (v - min) / (max - min) * plotH;
    ctx.beginPath(); ctx.arc(x, y, 4, 0, Math.PI * 2); ctx.fill();
  });
  ctx.fillStyle = 'rgba(16,35,63,.72)';
  ctx.font = '12px sans-serif';
  ctx.fillText(label, left, 18);
}

function drawMultiLineChart(canvas, items, series) {
  const { ctx, w, h } = setupCanvas(canvas);
  drawGrid(ctx, w, h);
  if (!items.length) return drawEmpty(ctx, w, h);
  const left = 38, right = 18, top = 24, bottom = 34;
  const plotW = w - left - right, plotH = h - top - bottom;
  series.forEach(([key, label], idx) => {
    const vals = items.map(x => Number(x[key] || 0));
    const colors = ['rgba(27,120,255,.95)', 'rgba(10,169,216,.95)', 'rgba(245,158,11,.95)'];
    ctx.strokeStyle = colors[idx % colors.length];
    ctx.lineWidth = 2.5;
    ctx.beginPath();
    vals.forEach((v, i) => {
      const x = left + (items.length === 1 ? plotW / 2 : plotW * i / (items.length - 1));
      const y = top + plotH - v / 100 * plotH;
      if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
    ctx.fillStyle = colors[idx % colors.length];
    ctx.fillText(label, left + idx * 58, 18);
  });
}

function drawErrorChart(canvas, items) {
  const { ctx, w, h } = setupCanvas(canvas);
  drawGrid(ctx, w, h);
  if (!items.length) return drawEmpty(ctx, w, h);
  const data = [
    ['幅度不足', items.reduce((a, x) => a + Number(x.error_range_not_enough || 0), 0)],
    ['下放过快', items.reduce((a, x) => a + Number(x.error_down_too_fast || 0), 0)],
    ['抖动明显', items.reduce((a, x) => a + Number(x.error_shake_too_much || 0), 0)],
    ['偏移提醒', items.reduce((a, x) => a + Number(x.error_side_warn || 0), 0)],
    ['偏移过大', items.reduce((a, x) => a + Number(x.error_side_too_much || 0), 0)]
  ];
  const max = Math.max(1, ...data.map(x => x[1]));
  const left = 45, top = 28, bottom = 44;
  const barW = Math.min(80, (w - 90) / data.length * 0.55);
  data.forEach(([name, val], i) => {
    const x = left + i * ((w - 90) / data.length) + 20;
    const barH = (h - top - bottom) * val / max;
    const y = h - bottom - barH;
    ctx.fillStyle = i === 0 ? 'rgba(27,120,255,.82)' : i === 1 ? 'rgba(245,158,11,.82)' : 'rgba(239,68,68,.78)';
    ctx.fillRect(x, y, barW, barH);
    ctx.fillStyle = 'rgba(16,35,63,.76)';
    ctx.font = '12px sans-serif';
    ctx.fillText(name, x - 6, h - 18);
    ctx.fillText(String(val), x + barW / 2 - 4, y - 8);
  });
}

async function sendChat() {
  const input = $('chatInput');
  const msg = input.value.trim();
  if (!msg) return;
  input.value = '';
  appendMsg('user', msg);
  appendMsg('bot', '正在思考中……', true);
  try {
    const data = await request('/api/ai/chat', { method: 'POST', body: JSON.stringify({ message: msg }) });
    const thinking = document.querySelector('.chat-msg.thinking');
    if (thinking) thinking.remove();
    appendMsg('bot', data.reply || '没有收到回复');
  } catch (e) {
    const thinking = document.querySelector('.chat-msg.thinking');
    if (thinking) thinking.remove();
    appendMsg('bot', '请求失败，请检查后端或 API Key。');
  }
}

function appendMsg(role, text, thinking = false) {
  const el = document.createElement('div');
  el.className = `chat-msg ${role} ${thinking ? 'thinking' : ''}`;
  el.textContent = text;
  $('chatBox').appendChild(el);
  $('chatBox').scrollTop = $('chatBox').scrollHeight;
}

async function loadProfile() {
  const data = await request('/api/user/profile');
  const p = data.profile || {};
  const form = $('profileForm');
  ['name','age','height','weight','goal','level','dumbbell_weight'].forEach(k => form.elements[k].value = p[k] ?? '');
}

async function saveProfile(e) {
  e.preventDefault();
  const form = $('profileForm');
  const body = {
    name: form.elements.name.value,
    age: Number(form.elements.age.value || 0),
    height: Number(form.elements.height.value || 0),
    weight: Number(form.elements.weight.value || 0),
    goal: form.elements.goal.value,
    level: form.elements.level.value,
    dumbbell_weight: Number(form.elements.dumbbell_weight.value || 0)
  };
  await request('/api/user/profile', { method: 'POST', body: JSON.stringify(body) });
  showToast('用户画像已保存');
}

window.addEventListener('resize', () => {
  if (currentPage === 'analytics') runSingle('analytics', loadAnalytics).catch(() => {});
  if (currentPage === 'dashboard') runSingle('dashboard', loadDashboard).catch(() => {});
});

document.addEventListener('visibilitychange', () => {
  if (!document.hidden) {
    connectLiveWS();
    refreshAll(true);
  }
});

// WebSocket 正常时，实时训练页不再高频 HTTP 轮询；只有 WS 断开才用 HTTP 兜底。
setInterval(() => {
  if (document.hidden || currentPage !== 'live' || liveWsConnected) return;
  runSingle('live', loadLive).catch(() => {});
}, LIVE_FALLBACK_POLL_INTERVAL_MS);

setInterval(() => {
  if (document.hidden) return;
  runSingle('device', loadDevice).catch(() => {});
}, DEVICE_POLL_INTERVAL_MS);

setInterval(() => {
  if (document.hidden) return;
  if (currentPage === 'dashboard') {
    runSingle('dashboard', loadDashboard).catch(() => {});
    runSingle('system', loadSystem).catch(() => {});
  }
  if (currentPage === 'analytics') runSingle('analytics', loadAnalytics).catch(() => {});
}, CHART_POLL_INTERVAL_MS);

const wakeBtn = $('saveWakeWordBtn');
if (wakeBtn) wakeBtn.addEventListener('click', () => runSingle('saveWakeWord', saveWakeWord).catch(() => showToast('保存唤醒词失败')));

connectLiveWS();
refreshAll(true);
