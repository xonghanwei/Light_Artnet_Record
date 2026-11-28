// ArtNetSdk.h — Light Artnet Record 第三方 SDK (C ABI)
//
// 面向第三方程序的协议无关接口:
//   * 输出: Art-Net 单播 / DMX512 串口
//   * 回放: 打开 .artrec, 由外部时间码驱动同步重演
//   * 录制: 宿主推送 DMX 帧与时间戳, 生成 .artrec
//
// 线程要求: 所有调用需与 ans_create() 所在 Qt 事件循环同一线程 (通常是 GUI 线程).
#ifndef ARTNET_SDK_H
#define ARTNET_SDK_H

#if defined(_WIN32)
#  if defined(ARTNET_SDK_BUILD)
#    define ANS_API __declspec(dllexport)
#  else
#    define ANS_API __declspec(dllimport)
#  endif
#else
#  define ANS_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArtNetSdk ArtNetSdk;

/* ===== 版本与生命周期 ===== */
ANS_API const char* ans_version(void);
ANS_API const char* ans_qt_version(void);

ANS_API ArtNetSdk* ans_create(void);
ANS_API void       ans_destroy(ArtNetSdk* sdk);

/* 最近一次错误 (UTF-8), 成功时为空字符串 */
ANS_API const char* ans_last_error(ArtNetSdk* sdk);

/*
 * 统一错误回调 (1.6 新增).
 * 同步接口失败 (返回 -1) 与运行期异步错误 (输出目标失败 / 时间码异常 / 降级通知)
 * 都会通过该回调上报, 同时仍写入 ans_last_error.
 * message 为 UTF-8, 仅在回调执行期间有效, 需要保存请自行复制;
 * 回调在 SDK 所在线程同步执行, 应尽快返回, 不要在回调内销毁 sdk.
 * 传 cb=NULL 取消注册. 返回 0 成功 / -1 sdk 无效.
 */
enum {
    ANS_ERR_GENERIC = 0,      // 一般接口错误 (参数 / 状态等)
    ANS_ERR_OUTPUT = 1,       // 输出目标失败 (Art-Net / DMX512 / sACN / NPU)
    ANS_ERR_TIMECODE = 2,     // 时间码源错误 (绑定失败 / 信号中断等)
    ANS_ERR_DMX_DEGRADED = 3, // DMX 降级通知: 无可用串口, 已切到 Art-Net 备用端口
    ANS_ERR_FILE = 4,         // 文件错误 (路径为空 / 不存在 / 格式或解析失败)
    ANS_ERR_DMX_PORT = 5,     // DMX512 串口参数错误
    ANS_ERR_UNIVERSE = 6,     // Universe 越界 / 非法
    ANS_ERR_UDP_ADDRESS = 7,  // UDP IP / 端口非法
    ANS_ERR_PARAMETER = 8     // 其他参数边界错误
};
typedef void (*AnsErrorCallback)(int code, const char* message, void* user);
ANS_API int ans_set_error_callback(ArtNetSdk* sdk, AnsErrorCallback cb, void* user);

/*
 * 统一消息回调 (1.7 新增): 在错误回调基础上增加 WARNING 级别.
 * 边界检查中"已回退默认值 / 已忽略非法项"以 ANS_SEV_WARNING 上报, 不返回 -1,
 * 不写 ans_last_error, 也不会触发旧的 AnsErrorCallback;
 * ERROR 级别与旧回调语义一致 (写 ans_last_error + 触发 AnsErrorCallback).
 * level 取值: ANS_SEV_WARNING=0 / ANS_SEV_ERROR=1; code 复用 ANS_ERR_* 分类.
 * message 为 UTF-8, 仅回调期间有效; 同步执行, 应尽快返回. cb=NULL 取消注册.
 */
enum { ANS_SEV_WARNING = 0, ANS_SEV_ERROR = 1 };
typedef void (*AnsMessageCallback)(int level, int code, const char* message, void* user);
ANS_API int ans_set_message_callback(ArtNetSdk* sdk, AnsMessageCallback cb, void* user);

/* ===== 输出目标 ===== */
/* 添加 Art-Net 单播目标, 返回目标 ID (>0), 失败返回 -1 */
ANS_API int ans_add_artnet_target(ArtNetSdk* sdk, const char* ip, int port);
/* 添加 DMX512 串口目标 (8N2), baudRate 传 0 使用 250000 */
ANS_API int ans_add_dmx512_target(ArtNetSdk* sdk, const char* portName, int baudRate);
/*
 * 1.1 新增: 添加 DMX512 串口目标并绑定 Universe。
 * encodedUniverse 为 15 位 Art-Net 编码 (0..32767); 传 -1 表示不过滤:
 *   串口一帧只能承载一个 Universe, 该端口按 Universe 升序轮转输出本帧的
 *   每一个 Universe, 保证节目中的全部 Universe 依次到达该端口。
 * 可多次调用, 同一实例的多路串口由 SDK 内部同步输出。
 */
ANS_API int ans_add_dmx512_target_ex(ArtNetSdk* sdk, const char* portName, int baudRate,
                                     int encodedUniverse);
/* 移除全部目标 (会先停止输出) */
ANS_API void ans_clear_targets(ArtNetSdk* sdk);

ANS_API int  ans_start_outputs(ArtNetSdk* sdk);
ANS_API void ans_stop_outputs(ArtNetSdk* sdk);

/* 直接发送一个 Universe 的 512 通道数据 (宿主人肉推送场景) */
ANS_API int ans_send_dmx(ArtNetSdk* sdk, int universe, const unsigned char* data, int length);

ANS_API unsigned long long ans_packets_sent(ArtNetSdk* sdk);

/* 1.1 新增: 逐端口 DMX512 输出状态 */
typedef struct AnsDmxPortStatus {
    char      port[32];       /* 串口名, 如 "COM3" (UTF-8, 以 \0 结尾) */
    int       open;           /* 1 = 串口当前已打开 */
    long long framesSent;     /* 该端口累计已上线帧数 */
    int       boundUniverse;  /* 绑定的 Universe (15 位编码); -1 = 未绑定/不过滤 */
} AnsDmxPortStatus;

/*
 * 查询第 index 个 DMX512 端口状态 (能力名 "dmx-port-status").
 * out == NULL: 返回 DMX512 端口总数 (能力探测/降级判断用);
 * index 越界或 sdk 无效: 返回 -1; 成功填写 *out 返回 0.
 */
ANS_API int ans_dmx_port_status(ArtNetSdk* sdk, int index, AnsDmxPortStatus* out);

/* ===== DMX512 输出降级 (1.4 新增) =====
 * 硬件 COM 口不足时的输出边界策略:
 *   - 无任何串口可用 -> 自动改用 Art-Net 输出 (默认广播 255.255.255.255:8000,
 *     发送全部 Universe); ans_start_outputs 仍返回 0, 用 ans_dmx_output_mode 查询;
 *   - 只打开部分串口 -> 仅映射到的 Universe 输出到串口, 其余 Universe 丢弃
 *     (可用 ans_dmx_degraded_universes 查询最近一帧被丢弃的域)。
 */
#define ANS_DMX_MODE_NORMAL           0  /* 正常: 串口足够 */
#define ANS_DMX_MODE_ARTNET_FALLBACK  1  /* 无串口: 已降级为 Art-Net:8000 */
#define ANS_DMX_MODE_PARTIAL          2  /* 串口不足: 未映射 Universe 丢弃 */

/*
 * 配置降级策略 (在 ans_start_outputs 之前调用).
 * fallbackIp 传 NULL/空 使用 "255.255.255.255"; fallbackPort<=0 使用当前备用端口
 * (组件默认 8000, 可用 ans_set_dmx_backup_port 修改);
 * enabled=0 关闭降级 (恢复"串口失败即报错"行为). 成功返回 0.
 */
ANS_API int ans_set_dmx_degrade(ArtNetSdk* sdk, const char* fallbackIp,
                                int fallbackPort, int enabled);

/* 当前 DMX 输出模式: ANS_DMX_MODE_*; sdk 无效返回 -1 */
ANS_API int ans_dmx_output_mode(ArtNetSdk* sdk);

/*
 * 备用输出端口 (Art-Net), 组件默认 8000.
 * 无可用串口时输出到该端口; port<=0 恢复默认 8000. 启动前调用.
 * 成功返回 0, sdk 无效返回 -1.
 */
ANS_API int ans_set_dmx_backup_port(ArtNetSdk* sdk, int port);

/* 查询当前备用端口 (默认 8000); sdk 无效返回 -1 */
ANS_API int ans_dmx_backup_port(ArtNetSdk* sdk);

/*
 * 最近一帧因串口不足被丢弃的 Universe 数; out 最多写 capacity 个,
 * 无丢弃时返回 0; sdk 无效返回 -1.
 */
ANS_API int ans_dmx_degraded_universes(ArtNetSdk* sdk, int* out, int capacity);

/* ===== 录制文件回放 (外部时间码同步) ===== */
/* 打开 .artrec, 0 成功 */
ANS_API int ans_open_recording(ArtNetSdk* sdk, const char* path);

/*
 * 送入外部时间码 (微秒), fps 为时间码帧率 (0=使用文件帧率, 2997 表示 29.97).
 * 返回: 0 已发送; 1 重复帧已忽略; -1 失败.
 */
ANS_API int ans_set_timecode(ArtNetSdk* sdk, long long timestampUs, int fps);
/*
 * 1.1 新增: 顺序推进时间码。
 * 目标帧与当前帧相同 -> 返回 1; 目标帧前进且跨度有限 -> 顺序读文件、只提交最后一帧;
 * 回退或跨度较大 -> 定位一次后输出。语义与 ans_set_timecode 相同 (0/1/-1)。
 */
ANS_API int ans_advance_timecode(ArtNetSdk* sdk, long long timestampUs, int fps);
/*
 * 1.1 新增: 全部已启用输出按各自协议格式发送 512 通道全 0。
 * 网络覆盖全部目标与已配置/已输出 Universe; DMX512 覆盖全部串口。
 * 返回 0 成功; -1 未创建输出。
 */
ANS_API int ans_blackout(ArtNetSdk* sdk);
/* SMPTE 便捷入口: hh:mm:ss:ff */
ANS_API int ans_set_timecode_smpte(ArtNetSdk* sdk, int hh, int mm, int ss, int ff, int fps);

ANS_API void      ans_reset_playback(ArtNetSdk* sdk);
/*
 * 1.1 新增: 暂停/恢复回放输出。
 * 暂停期间时间码驱动的帧输出被抑制 (ans_set_timecode / ans_advance_timecode /
 * smpte / 内建监听均返回 1 不发帧); 恢复后下一次时间码送入按当前位置输出。
 * ans_reset_playback 会清除暂停态。返回 0。
 */
ANS_API int       ans_set_playback_paused(ArtNetSdk* sdk, int paused);
ANS_API long long ans_current_frame(ArtNetSdk* sdk);
ANS_API int       ans_total_frames(ArtNetSdk* sdk);
ANS_API int       ans_frames_sent(ArtNetSdk* sdk);

/* ===== 传输控制 (1.2): 播放 / 暂停 / 停止 / 定位 ===== */
#define ANS_TRANSPORT_STOPPED 0
#define ANS_TRANSPORT_PLAYING 1
#define ANS_TRANSPORT_PAUSED  2

/* 播放: 从当前位置继续; 停止态则从第 0 帧开始并推进.
 * 外部时间码监听运行中 → 仅解除暂停 (由时间码驱动, 不启动内部时钟). 0 / -1. */
ANS_API int ans_play(ArtNetSdk* sdk);
/* 暂停: 停止推进并保持当前帧 (不再发新帧). 0 / -1. */
ANS_API int ans_pause(ArtNetSdk* sdk);
/* 停止: 停止推进并回到第 0 帧位置 (不自动发帧). 0 / -1. */
ANS_API int ans_stop(ArtNetSdk* sdk);
/* 定位到帧 (0 基): 立即输出该帧; 播放中从该帧继续推进. 0 / -1. */
ANS_API int ans_seek_frame(ArtNetSdk* sdk, long long frameIndex);
/* 定位到媒体时间 (微秒, 不含时间码偏移). 0 / -1. */
ANS_API int ans_seek_us(ArtNetSdk* sdk, long long mediaUs);
/* 传输状态: 0=停止 1=播放 2=暂停; -1 = sdk 无效. */
ANS_API int ans_transport_state(ArtNetSdk* sdk);
/* 当前媒体位置 (微秒, 不含时间码偏移). */
ANS_API long long ans_transport_position_us(ArtNetSdk* sdk);

/* 播放器同步: 宿主在播放器回调中调用, 把播放器传输事件映射为灯光传输.
 *   event: ANS_PLAYER_PLAY / PAUSE / STOP / SEEK
 *   value: 仅 SEEK 使用, 为播放器媒体时间 (微秒). */
#define ANS_PLAYER_PLAY  0
#define ANS_PLAYER_PAUSE 1
#define ANS_PLAYER_STOP  2
#define ANS_PLAYER_SEEK  3
ANS_API int ans_player_event(ArtNetSdk* sdk, int event, long long value);

/* ===== 外部直接输入接口组 (1.2) =====
 * 供外部控台/播放器/协议网关直接推送时间码与节目选择, 不依赖内建时钟.
 * 返回: 0 成功 / -1 失败 (详见 ans_last_error); 时间码接口在帧未变化时返回 1.
 *
 * 调用顺序约定:
 *   1) ans_playlist_insert / ans_playlist_add 准备节目;
 *   2) ans_input_file_index / ans_input_file_name 选定节目;
 *   3) 每帧调用 ans_input_timecode 或 ans_input_timecode_smpte 推送时间码.
 * 线程约定: 与 SDK 其他接口相同, 须在创建 SDK 的同一线程调用 (非线程安全).
 */
/* 推送媒体时间码 (微秒); fps<=0 使用文件帧率 */
ANS_API int ans_input_timecode(ArtNetSdk* sdk, long long timestampUs, int fps);
/* 推送 SMPTE 字符串时间码 "HH:MM:SS:FF" 或 "HH:MM:SS;FF" (drop-frame 用 ';') */
ANS_API int ans_input_timecode_smpte(ArtNetSdk* sdk, const char* smpte, int fps);
/* 按索引选定当前播放节目 (等价 ans_playlist_select, 额外返回节目总数便于校验) */
ANS_API int ans_input_file_index(ArtNetSdk* sdk, int index);
/* 按文件名选定当前播放节目 (UTF-8, 规则同 ans_playlist_find) */
ANS_API int ans_input_file_name(ArtNetSdk* sdk, const char* name);

/* ===== 多节目播放列表 (1.2) ===== */
/* 清空播放列表并关闭当前回放文件 (不停止输出). */
ANS_API void ans_playlist_clear(ArtNetSdk* sdk);
/* 追加一个 .artrec 节目文件, 返回索引 (从 0 起); 失败 -1. */
ANS_API int  ans_playlist_add(ArtNetSdk* sdk, const char* path);
/* 节目总数; sdk 无效 -1. */
ANS_API int  ans_playlist_count(ArtNetSdk* sdk);
/* 当前激活节目索引; -1 = 无. */
ANS_API int  ans_playlist_current(ArtNetSdk* sdk);
/* 激活第 index 个节目: 打开该文件, 复位当前帧与发送计数基线; 返回 0 / -1. */
ANS_API int  ans_playlist_select(ArtNetSdk* sdk, int index);
/* 切换到下一个节目 (循环); 返回新索引, 失败 -1. 切换前正在播放则继续播放新文件. */
ANS_API int  ans_playlist_next(ArtNetSdk* sdk);
/* 切换到上一个节目 (循环); 返回新索引, 失败 -1. 同上. */
ANS_API int  ans_playlist_prev(ArtNetSdk* sdk);
/*
 * 在 index 处插入节目 (动态添加). index 越界时追加到末尾.
 * 返回新节目索引 (>=0); 失败 -1. 若插入位置 <= 当前索引, 当前索引自动后移, 播放不中断.
 */
ANS_API int  ans_playlist_insert(ArtNetSdk* sdk, int index, const char* path);
/*
 * 按索引删除节目 (动态删除).
 * - 删除的是当前节目: 停止播放并复位 (ans_playlist_current → -1);
 * - 删除的是当前节目之前的项: 当前索引自动前移, 播放不中断.
 * 返回 0; 索引越界或录制中返回 -1.
 */
ANS_API int  ans_playlist_remove(ArtNetSdk* sdk, int index);
/* 按名称删除节目 (规则同 ans_playlist_find, 支持中文). 返回被删除的索引 / -1. */
ANS_API int  ans_playlist_remove_name(ArtNetSdk* sdk, const char* name);
/* 读取第 index 个节目路径 (UTF-8); out==NULL 时仅校验索引. 0 成功 / -1 越界. */
ANS_API int  ans_playlist_path(ArtNetSdk* sdk, int index, const char** outPath);
/*
 * 按名称查找节目 (支持 UTF-8 中文文件名). 匹配优先级:
 *   1) 完整路径相等
 *   2) 文件名 (basename) 相等
 *   3) 不含扩展名的文件名相等
 * 匹配前做 Unicode NFC 归一化 + 路径分隔符统一 ('\' 视同 '/'),
 * 忽略首尾空白与大小写. 返回索引 (>=0); 未找到 -1.
 */
ANS_API int  ans_playlist_find(ArtNetSdk* sdk, const char* name);
/*
 * 按名称激活节目 (指定当前播放的灯光文件), 规则同 ans_playlist_find.
 * 若切换前正在播放, 成功后自动从新文件头继续播放. 返回 0 / -1.
 */
ANS_API int  ans_playlist_select_name(ArtNetSdk* sdk, const char* name);

/* ===== 灯光文件 ↔ 素材文件关联表 (1.3) =====
 * 时间码报文里的 material / materialIndex 指的是「素材」(视频/媒体文件),
 * 必须通过关联表映射到「灯光文件」(.artrec), 否则无法确定播放哪个节目.
 *
 * 关联表格式 (UTF-8 JSON, 同时保存播放列表顺序):
 *   {
 *     "format": "LAT-MATERIAL-MAP",
 *     "version": 1,
 *     "entries": [
 *       { "lighting": "D:/shows/开场灯光.artrec",
 *         "material": "片头_showcase.mp4", "materialIndex": 2 }
 *     ]
 *   }
 * 字段: lighting 必填; material / materialIndex 至少一个.
 *
 * 匹配优先级: 关联表(索引+名称) > 关联表素材名 > 关联表素材索引 >
 *             旧行为(索引视为播放列表索引) > 按素材名匹配灯光文件名.
 */
/* 追加「灯光文件 + 素材」并记录关联; 返回索引 / -1. 已设置关联表路径时自动保存. */
ANS_API int  ans_playlist_add_pair(ArtNetSdk* sdk, const char* lightingPath,
                                   const char* material, int materialIndex);
/*
 * 单字符串格式追加节目并记录关联. 格式:
 *   "灯光文件|素材名"            (无素材索引)
 *   "灯光文件|素材名|素材索引"    (索引 >= 0)
 *   "灯光文件||素材索引"          (仅索引)
 * 分隔符 '|' (Windows 路径非法字符, 不会与盘符冲突).
 * 返回新索引 / -1; 解析失败时原因见 ans_last_error.
 */
ANS_API int  ans_playlist_add_spec(ArtNetSdk* sdk, const char* spec);
/* 在 index 处插入「灯光文件 + 素材」(越界追加); 返回新索引 / -1. 自动保存. */
ANS_API int  ans_playlist_insert_pair(ArtNetSdk* sdk, int index, const char* lightingPath,
                                      const char* material, int materialIndex);
/* 修改/建立第 index 个节目的素材关联; material 可为 NULL, materialIndex 可为 -1. 自动保存. 0 / -1. */
ANS_API int  ans_playlist_set_material(ArtNetSdk* sdk, int index,
                                       const char* material, int materialIndex);
/* 读取第 index 个节目的素材关联; outMaterial/outMaterialIndex 可为 NULL. 0 / -1. */
ANS_API int  ans_playlist_material(ArtNetSdk* sdk, int index,
                                   const char** outMaterial, int* outMaterialIndex);
/* 把关联表(含播放列表顺序)保存到 path; 成功后该路径成为自动维护目标. 0 / -1. */
ANS_API int  ans_material_map_save(ArtNetSdk* sdk, const char* path);
/* 从 path 载入关联表: 重建播放列表与关联; 成功后该路径成为自动维护目标. 0 / -1. */
ANS_API int  ans_material_map_load(ArtNetSdk* sdk, const char* path);

/* ===== 协议触发选节目 (1.2) =====
 * 多文件场景下, 协议必须能指明目标节目 —— 支持「索引」或「文件名」两种方式.
 *
 * LATRIG v1 (兼容, 12 字节):
 *   0..7   magic "LATRIG01"; 8..11 int32 code
 *
 * LATRIG v2 (16+N 字节, 推荐):
 *   0..7   magic "LATRIG02"
 *   8      uint8  kind     0 = 按索引, 1 = 按文件名
 *   9..11  uint8[3] 保留 (填 0)
 *   12..15 int32  index    小端; kind=0 时有效 (0 基, 越界忽略)
 *   16..    char[] name     UTF-8, 长度 = 包长-16 (1..255); kind=1 时有效
 *                          可传完整路径或仅文件名, 匹配规则同 ans_playlist_find
 *
 * code/索引解析优先级: 命中绑定 -> 绑定节目; 否则 code 视为 0 基索引, 越界则忽略.
 * MIDI 触发: Program Change (0xCn pp) 的 pp 即 code (0..127).
 */
/* 绑定 触发码 -> 节目索引 (同 code 覆盖); 0 / -1. */
ANS_API int  ans_bind_trigger(ArtNetSdk* sdk, int code, int playlistIndex);
/* 清空全部绑定. */
ANS_API void ans_clear_triggers(ArtNetSdk* sdk);
/* 绑定条目数; -1. */
ANS_API int  ans_trigger_count(ArtNetSdk* sdk);
/* 读取第 i 条绑定, outCode/outIndex 可为 NULL; 0 / -1. */
ANS_API int  ans_trigger_at(ArtNetSdk* sdk, int i, int* outCode, int* outIndex);
/* 宿主直接投递触发码 (自定义协议桥接): 0 已切换; 1 无匹配; -1 失败. */
ANS_API int  ans_deliver_trigger(ArtNetSdk* sdk, int code);
/* 按文件名直接切换 (自定义协议桥接): 0 已切换; 1 未找到; -1 失败. */
ANS_API int  ans_deliver_trigger_name(ArtNetSdk* sdk, const char* name);

#define ANS_TRIGGER_SOURCE_UDP  1  /* param = UDP 监听端口, 0 = 6460 */
#define ANS_TRIGGER_SOURCE_MIDI 2  /* param = MIDI 输入设备索引, -1 = 自动 */
/* 内建触发监听 (需 Qt 事件循环); 0 / -1. 可与时间码监听并存, 但 MIDI 设备会互斥. */
ANS_API int  ans_start_trigger_listener(ArtNetSdk* sdk, int source, int param);
ANS_API void ans_stop_trigger_listener(ArtNetSdk* sdk);

/* ===== 外部时间码接口 (同步重演) ===== */

/* 回放文件信息 */
typedef struct AnsPlaybackInfo {
    int       frameRateX100;    /* 2400 / 2500 / 2997 / 3000 / 6000 */
    int       totalFrames;      /* 总帧数 */
    long long totalDurationUs;  /* 总时长 (微秒) */
    int       universeCount;    /* Universe 数量 */
} AnsPlaybackInfo;

/*
 * 1.1 新增: 读取节目包含的 Universe 编码列表 (15 位 Art-Net)。
 * 返回节目 Universe 总数; capacity 不足时只写入前 capacity 个; 未打开返回 -1。
 */
ANS_API int ans_playback_universes(ArtNetSdk* sdk, int* encodedOut, int capacity);

/*
 * 1.5 新增: 重演输出按 Universe 过滤。
 * encodedUniverses 为 15 位 Art-Net 编码数组 (0..32767), count 为其长度;
 * count<=0 或 encodedUniverses==NULL 等价于“不过滤”, 即维持当前全 Universe 输出。
 * 过滤只影响回放输出 (ans_set_timecode / ans_advance_timecode / 内建时钟等),
 * 不影响 ans_send_dmx 与录制; 打开新文件后过滤集合保持不变, 可随时重设。
 * 返回 0 成功; -1 sdk 无效。
 */
ANS_API int ans_set_playback_universe_filter(ArtNetSdk* sdk,
                                             const int* encodedUniverses, int count);
/* 清除过滤, 恢复输出全部 Universe。返回 0; sdk 无效 -1。 */
ANS_API int ans_clear_playback_universe_filter(ArtNetSdk* sdk);

/* 1.1 新增: 能力查询, 返回 1 表示支持 */
ANS_API int ans_has_capability(const char* name);

/* 内建时间码监听源 (组件仅支持 MIDI 与 UDP, 不依赖音视频解码) */
#define ANS_TC_SOURCE_ARTNET 1  /* Art-Net TimeCode (OpCode 0x0D00, UDP) */
#define ANS_TC_SOURCE_MTC    2  /* MIDI Time Code (WinMM / ALSA) */
#define ANS_TC_SOURCE_UDP    3  /* 约定 UDP 时间码: JSON / LATCU / MTC·SysEx (见文档 6.12) */
#define ANS_TC_SOURCE_EXTERNAL 4 /* 进程内推送: 宿主/第三方组件直接提交时间码帧 (见文档 6.12.4) */

/*
 * 时间码基准偏移: 外部时间码 01:00:00:00 对应文件第 0 帧时传 3600000000.
 * 所有送入的时间码都会先减去该偏移再定位帧.
 */
ANS_API void ans_set_timecode_offset(ArtNetSdk* sdk, long long offsetUs);

/*
 * 送入 SMPTE 字符串 "HH:MM:SS:FF".
 * 分隔符用 ';' (如 "01:00:00;00") 表示 29.97/59.94 丢帧计数.
 * fps: 0=文件帧率, 2997=29.97, 5994=59.94, 其它为该帧率.
 */
ANS_API int ans_set_timecode_string(ArtNetSdk* sdk, const char* smpte, int fps);

/* 直接按帧号驱动 (MTC/LTC 解码器已给出帧计数时使用) */
ANS_API int ans_set_timecode_frame(ArtNetSdk* sdk, long long frameIndex, int fps);

/* 回放状态: 0=未打开 1=就绪 2=已收到时间码 */
ANS_API int ans_playback_state(ArtNetSdk* sdk);

/* 读取回放文件信息, 0 成功 */
ANS_API int ans_playback_info(ArtNetSdk* sdk, AnsPlaybackInfo* info);

/* ===== 1.8 新增: 直接读取文件帧 (不回放输出) =====
 *
 * 语义: 读一帧返回一帧, 读 N 帧返回 N 帧; 一次调用返回所请求的全部帧.
 * 支持 .artrec (Art-Net, v1/v2). 读取不触发输出, ans_frames_sent 不变.
 */

/* 单帧信息 */
typedef struct AnsFrameInfo {
    long long timestampUs;    /* 帧时间戳 (微秒) */
    int       protocol;       /* 0=ArtNet 1=Dmx512 2=Sacn */
    int       endpointCount;  /* 本帧端点数量 */
    int       dataLength;     /* 本帧数据区总字节 (含端点头) */
    int       hours;          /* SMPTE 时 (0x0201 文件为显式值; 旧文件按帧率换算) */
    int       minutes;        /* SMPTE 分 */
    int       seconds;        /* SMPTE 秒 */
    int       frames;         /* SMPTE 帧 */
    int       dropFrame;      /* 1 = 29.97 丢帧模式 */
} AnsFrameInfo;

/* 端点数据块头; 每帧数据区开头起重复 endpointCount 次, 后接数据 */
typedef struct AnsEndpointHeader {
    int endpointIndex;  /* 端点表下标 */
    int protocol;       /* 0=ArtNet 1=Dmx512 2=Sacn */
    int address;        /* Art-Net 编码 universe / DMX 端口号 / sACN universe */
    int length;         /* 后续数据字节数 */
} AnsEndpointHeader;

/*
 * startFrame: 起始帧号 (0 基); -1 表示末帧
 * count:      请求帧数 (1 = 读一帧, N = 读 N 帧)
 * infos:      可为 NULL; 非 NULL 时 infoCapacity 必须覆盖实际读取帧数
 * data:       调用方缓冲区, 按帧依次存放 [AnsEndpointHeader × endpointCount + 数据]
 * outDataLength: 成功时输出实际写入字节数; 查询或容量不足时输出完整所需字节数
 * 返回:       实际读取帧数; 0 = 无数据/越界; -1 = 失败 (原因见 ans_last_error)
 *
 * 两阶段用法: data==NULL 或 dataCapacity<=0 时只回填 infos 与 outDataLength
 *             (所需总字节数), 用于调用方分配缓冲区.
 * 1.9 起: infos 或 data 容量不足均返回 -1, 不返回部分帧; outDataLength 仍给完整所需值.
 *         所需字节数超过 int 上限时返回 -1 且 outDataLength=0, 禁止截断.
 * 批量数据按 infos[i].dataLength 逐帧切分.
 */
ANS_API int ans_read_frames(ArtNetSdk* sdk, long long startFrame, int count,
                            AnsFrameInfo* infos, int infoCapacity,
                            unsigned char* data, int dataCapacity,
                            int* outDataLength);

/*
 * 按 SMPTE 时间码定位最近帧 (等距取较前一帧).
 * h/m/s/f 为时码字段; dropFrame 非 0 表示 29.97/59.94 丢帧时码.
 * outIndex: 返回帧号; 早于首帧返回 0, 晚于末帧返回末帧.
 * 返回: 0 成功; -1 失败.
 */
ANS_API int ans_find_frame_by_timecode(ArtNetSdk* sdk, int hours, int minutes,
                                       int seconds, int frames, int dropFrame,
                                       long long* outIndex);

/*
 * 按 SMPTE 时间码定位后读取 count 帧, 语义与 ans_read_frames 完全一致.
 */
ANS_API int ans_read_frames_at_timecode(ArtNetSdk* sdk, int hours, int minutes,
                                        int seconds, int frames, int dropFrame,
                                        int count, AnsFrameInfo* infos,
                                        int infoCapacity, unsigned char* data,
                                        int dataCapacity, int* outDataLength);

/*
 * 内建时间码监听: DLL 自己接收外部时间码并驱动回放 (无需宿主转发).
 * 需要调用线程存在 Qt 事件循环 (宿主为 Qt 程序, 或自行调用 processEvents).
 * source: ANS_TC_SOURCE_ARTNET → param = UDP 监听端口 (0=6454)
 *         ANS_TC_SOURCE_MTC    → param = MIDI 输入设备索引 (-1=自动)
 *         ANS_TC_SOURCE_UDP    → param = UDP 监听端口 (0=6461, JSON/LATCU/SysEx)
 *         ANS_TC_SOURCE_EXTERNAL → param 忽略; 由 ans_submit_timecode_frame 推送
 * fps: 0=使用文件帧率. 返回 0 成功.
 */
ANS_API int  ans_start_timecode_listener(ArtNetSdk* sdk, int source, int param, int fps);
ANS_API void ans_stop_timecode_listener(ArtNetSdk* sdk);

/*
 * 提交一帧第三方时间码消息 (8 字段, 与 Qt 信号 timecodeFrame 签名一致).
 * 需先以 ANS_TC_SOURCE_EXTERNAL 启动监听.
 * 时间来源优先级: timecode (按 frameRate 解析) > ptsUs; 两者都无效则忽略.
 * material / materialIndex 命中关联表 (6.15) 时自动切换灯光文件.
 * sequence < 0 表示未提供, 由组件自动递增.
 * 返回 0 已接受 / -1 监听未启动或参数无效 (原因见 ans_last_error).
 */
ANS_API int  ans_submit_timecode_frame(ArtNetSdk* sdk, const char* role, double frameRate,
                                       const char* timecode, const char* material,
                                       int materialIndex, long long ptsUs,
                                       long long wallMsEpoch, long long sequence);

/* ===== 录制 (宿主推送帧) ===== */
/*
 * universes: encoded universe 数组 (net/subnet/universe, 0-32767).
 * fps: 文件帧率, 0 使用 30.
 */
ANS_API int ans_start_recording(ArtNetSdk* sdk, const char* path, int fps,
                                const int* universes, int universeCount);

/*
 * 写入一帧: tsUs 时间戳, count 为 universe 数量,
 * dmxData[i]/dmxLen[i] 对应 universes[i] 的 DMX 数据 (取前 512 字节).
 */
ANS_API int ans_record_frame(ArtNetSdk* sdk, long long timestampUs,
                             const int* universes,
                             const unsigned char* const* dmxData,
                             const int* dmxLen, int count);

ANS_API int       ans_stop_recording(ArtNetSdk* sdk);
ANS_API long long ans_recorded_frames(ArtNetSdk* sdk);

/*
 * 冻结版 (v2) 录制: 写入原始 ArtDmx 包. Art-Net 容器不存端点表.
 * fps: 文件帧率; timecodeHasFrames: 非 0 表示帧级时间码 (写入时按 hh:mm:ss:ff),
 *      0 表示秒级 (按距首帧经过时间生成).
 * universes/universeCount: 供调用方记录用途, Art-Net 容器不落盘.
 */
ANS_API int ans_start_recording_ex(ArtNetSdk* sdk, const char* path, int fps,
                                   const int* universes, int universeCount,
                                   int timecodeHasFrames);

/*
 * 写入一个原始 ArtDmx 包 (一次调用写一帧). timestampUs 用于生成时间码.
 */
ANS_API int ans_record_packet(ArtNetSdk* sdk, long long timestampUs,
                              const unsigned char* packet, int length);

/* ===== 自检 ===== */
/* 生成临时 .artrec → 录制接口写入 → 回放接口按时间码发送 → 本机 UDP 校验 */
ANS_API int         ans_selftest(void);
ANS_API const char* ans_selftest_result(void);

#ifdef __cplusplus
}
#endif

#endif // ARTNET_SDK_H
