// 多重打击（Multi Hit）——正式版最小实现：界面上只有"启用开关 + 倍率输入框 + 一句提示"。
//
// 机制（推导过程与实测记录见 AI接手文件 §9.26~§9.29）：
//   游戏里有一个"命中结算"原生函数（下称 burst）。复刻 Tokky-NTE 的两步做法：
//     ① 钩住 burst，在 detour 里用**同一组参数**把原函数再调 N-1 次；
//     ② 同时钩住 burst 内部调用的节流判定函数（下称 gate），让它恒返回 1（放行）。
//        burst 开头是 `if (!gate(...)) return;`，不放行的话我们的重入会被直接挡掉。
//   实测：20 倍小怪 2 下、50 倍 1 下；倍率 200 会被服务端踢下线，所以上限取 100。
//
// 地址来源（仓库规则：偏移与签名必须有 Profile、validator 与降级行为，不能硬编码在插件里）：
//   两条特征码写在 profiles/nte/nte-current.json 的 nte.multi-hit.burst / nte.multi-hit.gate，
//   插件运行时从宿主正在用的那份 Profile 读出 pattern，交给 anomaly.interop.signature 解析。
//   读不到或匹配失败 ⇒ 保持惰性，面板写明原因，绝不猜地址。

#include "anomaly/sdk/cpp.hpp"
#include "anomaly/sdk/services/interop.h"
#include "anomaly/sdk/services/ui.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>

namespace {

// ——— 界面文案：面板标题、开关、输入框 ———
// 面板标题后缀的版本号与那句提示词都从 manifest.json 读（见 LoadManifestIdentity），
// 所以改版本号或改提示词只需要动 manifest.json，不用重新编译。
// 身份必须与 manifest.json 的 id 一字不差，否则宿主拒绝加载
//   （`plugin identity mismatch: manifest=… descriptor=…` ⇒ state=faulted）。
//   本仓库是**公开发布版**。1.2.0 起 id 由 `anomaly.builtin.multi-hit-mini` 改为
//   `zhengfeng.multi-hit` —— 宿主 3.x 的清单 schema 要求 id **恰好两段**，
//   原来的三段 id 在新宿主上直接 validate 失败（`does not match regex pattern`），
//   不是可选项。代价：升级后要在插件列表里重新启用一次。
//   同一份源码在本地还有一个测试版产物（换 id / 标题），只用于开发验证，不对外发布。
constexpr char kPluginId[] = "zhengfeng.multi-hit";
constexpr char kPanelTitle[] = "多重打击";
constexpr char kEnableLabel[] = "启用多重打击";
constexpr char kMultiplierLabel[] = "每次结算几次（2-100）";
constexpr char kFallbackVersion[] = "1.2.0";
constexpr char kFallbackHint[] = "建议倍率控制在50以下，超过可能造成卡顿、被服务器踢等异象";

// 倍率上限 100：实测 50 安全、200 会被服务端踢下线（AI接手文件 §9.29）。
constexpr std::uint32_t kMinMultiplier = 2U;
constexpr std::uint32_t kMaxMultiplier = 100U;
constexpr std::uint32_t kDefaultMultiplier = 50U;

constexpr char kSymbolBurst[] = "nte.multi-hit.burst";
constexpr char kSymbolGate[] = "nte.multi-hit.gate";
constexpr char kSymbolGWorld[] = "ue5.GWorld";
constexpr char kModuleName[] = "HTGame.exe";
constexpr char kSectionName[] = ".text";

// ——— 内置特征码（2026-11-29 归一：回到 11-07 验证过能用的「真身」）———
//   ⛔ 今天走过的弯路（务必别再犯）：
//     ① 先按 3.1.2 profile 的 nte.HTAbilityCharacter.BroadcastCharacterOnDamaged 去 hook，
//        那是 UFunction 的 native **thunk**（签名 (object, FFrame&, result)，只负责参数打包+转发）。
//        重放它只会让伤害数字多弹，血量不变；方向判据 `*(b+0xa8)` 也必然失效（rdx 是 FFrame*）。
//     ② 后来用「带具体 jz 偏移」的完整 pattern 去扫真身，0 命中 ⇒ 误判成「函数被游戏改掉了」。
//        实际是偏移会随重编译变化，**必须用通配**。
//     ③ 记忆里 10-07 早就记过这一条：「MultiHit = 钩错层（钩反射包装器 UFunction::Func 而
//        游戏 C++ 直调真身），改钩真身后成功」。今天原样重演了一次。
//   现在两条都在原地、且都**没被宿主 hook**（原始字节）：
//     burst 0x1477B45E0：test rdx,rdx / jz / push rdi / sub rsp,60h / mov rdi,rcx / test r8,r8 / jz
//     gate  0x1477B0580：mov rax,rsp / 存 rbx,rsi,rdi / push rbp,r12-r15 / lea rbp,[rax-57h] / sub rsp,0D0h
constexpr char kBuiltinBurst[] =
    "48 85 D2 0F 84 ?? ?? 00 00 57 48 83 EC 60 48 8B F9 4D 85 C0 0F 84 ?? ?? 00 00 "
    "48 89 5C 24 70 48";
constexpr char kBuiltinGate[] =
    "48 8B C4 48 89 58 08 48 89 70 18 48 89 78 20 55 41 54 41 55 41 56 41 57 48 8D "
    "68 A9 48 81 EC D0";

// 特征码来源：L=profiles-local，P=官方 profile，B=内置兜底
enum class PatternSource : std::uint8_t { None = 0, Local, Bundled, Builtin };

// ——— 方向过滤（2026-10-20 移植自工具箱 0.11.0）———
// 症状（用户报的 bug）：burst 对「谁打谁」不敏感 ⇒ 敌人打我的伤害也被放大。
// 判据（由 120 条现场抓包 + 反汇编定死）：
//   burst(a=rcx, b=rdx, c=r8, ...) 里 `mov rbx,[rdx+0xa8]` ⇒ b 是本次结算的「施放者对象」，
//   *(b+0xa8) 是施放者所属 Pawn；burst 把 rbx 原样作为 gate 的第 2 个参数传下去。
//   实测：我方三个角色各自对应固定的 b，*(b+0xa8) 恒等于本地玩家 Pawn；
//         敌人打我的结算走另外几个 b，*(b+0xa8) 是敌人 Pawn（≠ 本地 Pawn）。
//   ⇒ 只有 *(b+0xa8) == 本地 Pawn 才放大；其余（含敌人打我）走游戏原本逻辑。
//   ⚠️ 认不出本地 Pawn 时**不放大** —— 宁可少放大，绝不放大敌人。
constexpr std::ptrdiff_t kCauserPawnOffset = 0xa8;

// GWorld 解析链（Profile 的 world.chain，与 acli.py 实测一致）：
//   GWorld(+0x230) -> GameInstance(+0x38) -> LocalPlayers.data -> [0]
//        -> LocalPlayer(+0x30) -> PlayerController(+0x308) -> Pawn
constexpr std::ptrdiff_t kWorldToGameInstance = 0x230;
constexpr std::ptrdiff_t kGameInstanceToLocalPlayers = 0x38;
constexpr std::ptrdiff_t kLocalPlayerToController = 0x30;
constexpr std::ptrdiff_t kControllerToPawn = 0x308;

// GWorld 符号解析：rip-rel32, offset=3, instructionSize=7（见 Profile）。
constexpr std::size_t kGWorldDispOffset = 3;
constexpr std::size_t kGWorldInstrSize = 7;

// burst 与 gate 都是 5 参数原生函数：x64 下前 4 个走 rcx/rdx/r8/r9，第 5 个在 [rsp+0x28]
// （反汇编逐条核对过：burst 读 [rsp+0x90]、gate 读 [rbp+0x7f]，换算后都是入口 +0x28）。
// 真身签名（11-07 实证）：burst(a=rcx, b=rdx, c=r8, d=r9, e=[rsp+0x28])，5 个指针。
// ⛔ 不要照 UFunction thunk 的 3 参数写 —— 那是包装器，见 kBuiltinBurst 上方注释。
using NativeFn = void*(__fastcall*)(void*, void*, void*, void*, void*);

struct Context final {
    const AnomalyHostApiV1* host{};
    const AnomalyUiServiceV1* ui{};
    const AnomalyHookServiceV1* hook{};
    const AnomalySignatureServiceV1* signature{};

    NativeFn burst_original{};
    NativeFn gate_original{};
    AnomalyGenerationHandleV1 burst_hook{};
    AnomalyGenerationHandleV1 gate_hook{};
    // 两条特征码各自实际来自哪里（profiles-local / 官方 profile / 内置兜底），用于面板诊断
    PatternSource burst_src{PatternSource::None};
    PatternSource gate_src{PatternSource::None};
    std::atomic<std::uint64_t> bursts{};
    std::atomic<std::uint64_t> replays{};

    std::atomic<int> enabled{0};
    std::atomic<std::uint32_t> multiplier{kDefaultMultiplier};

    // 本地玩家 Pawn（每帧在 Update 里刷新；0 = 认不出）。只供方向过滤读。
    std::atomic<std::uintptr_t> local_pawn{0};
    // GWorld 的「存储地址」（符号命中的那条 mov 指令所在处，再 +7+disp 得到变量地址）。
    std::uintptr_t gworld_slot{};
    std::atomic<std::uint64_t> skipped_foreign{};   // 因方向过滤跳过的敌方结算次数

    int window_open{1};
    char status[192]{"正在等待游戏模块…"};
    std::uint64_t next_try_ms{};
    // 2026-11-29：失败重试必须退避。Arm 里要读 512KB profile + 全 `.text` 扫描，
    // 固定每 2 秒重试一次会把 p99 直接顶到百毫秒级（实测 177ms）。
    std::uint32_t retry_backoff_ms{5000U};
};

Context* g_context{};             // detour 没有 user 参数，只能从这里取状态
thread_local bool t_replaying{};  // 重入守卫：防止我们自己的重放再被放大

// manifest.json 里拿到的身份信息：版本号挂到面板标题后面，description 就是面板上的提示词。
struct ManifestIdentity final {
    char version[32];
    char title[96];
    char hint[512];
};

ManifestIdentity g_identity{};

// 重放期间置位，任何退出路径都会复位（含原函数里抛出的异常/远跳）。
struct ReplayGuard final {
    ReplayGuard() noexcept { t_replaying = true; }
    ~ReplayGuard() noexcept { t_replaying = false; }
    ReplayGuard(const ReplayGuard&) = delete;
    ReplayGuard& operator=(const ReplayGuard&) = delete;
};

bool Amplifying() noexcept {
    return t_replaying ||
           (g_context != nullptr && g_context->enabled.load(std::memory_order_relaxed) != 0);
}

// ——— 方向过滤用的只读小工具（全部 SEH 保护）———

template <typename T>
bool ReadValue(const void* address, T& value) noexcept {
    if (address == nullptr) return false;
    __try {
        std::memcpy(&value, address, sizeof(T));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::uintptr_t ReadPtr(const std::uintptr_t base, const std::ptrdiff_t offset) noexcept {
    if (base == 0) return 0;
    std::uintptr_t value = 0;
    return ReadValue(reinterpret_cast<const void*>(base + offset), value) ? value : 0;
}

// 本次结算的施放者 Pawn（burst 参数 b 的 +0xa8）。只读。
std::uintptr_t CauserPawn(const void* causer) noexcept {
    return ReadPtr(reinterpret_cast<std::uintptr_t>(causer), kCauserPawnOffset);
}

// 本地玩家 Pawn（Update 每帧刷新进 local_pawn）。0 = 认不出。
std::uintptr_t LocalPawnNow() noexcept {
    return g_context != nullptr ? g_context->local_pawn.load(std::memory_order_relaxed) : 0;
}

// ★ 方向判据：这一击是不是「我自己打出去的」。认不出本地 Pawn ⇒ false（不放大）。
bool IsOwnHit(const void* causer) noexcept {
    const std::uintptr_t pawn = LocalPawnNow();
    if (pawn == 0) return false;
    return CauserPawn(causer) == pawn;
}

// 沿 GWorld 链取本地 Pawn：GWorld -> GI -> LocalPlayers[0] -> PC -> Pawn。
// 任何一环读失败都返回 0（调用方据此不放大）。只读，不调用任何宿主服务。
std::uintptr_t ResolveLocalPawn(const std::uintptr_t gworld_slot) noexcept {
    if (gworld_slot == 0) return 0;
    const std::uintptr_t world = ReadPtr(gworld_slot, 0);
    if (world == 0) return 0;
    const std::uintptr_t game_instance = ReadPtr(world, kWorldToGameInstance);
    if (game_instance == 0) return 0;
    const std::uintptr_t players_data = ReadPtr(game_instance, kGameInstanceToLocalPlayers);
    if (players_data == 0) return 0;
    const std::uintptr_t local_player = ReadPtr(players_data, 0);  // LocalPlayers.data[0]
    if (local_player == 0) return 0;
    const std::uintptr_t controller = ReadPtr(local_player, kLocalPlayerToController);
    if (controller == 0) return 0;
    return ReadPtr(controller, kControllerToPawn);
}

// ——— 一次性诊断（2026-11-29）———
// 背景：hook 两头都装上了（入口变 E9），但功能无效。指针链已验证可通（Pawn 拿得到），
// 所以要把 burst 的真实参数抓出来看：b 到底是什么、*(b+0xa8) 等不等于本地 Pawn。
// ⚠ 只在前 20 次调用时写，且仅在开关打开时；测完可整段删除。
std::atomic<std::uint32_t> g_diag_count{0};

void DiagBurst(const void* b, const std::uintptr_t causer, const std::uintptr_t pawn,
               const std::uint32_t multiplier) noexcept {
    const std::uint32_t n = g_diag_count.fetch_add(1U, std::memory_order_relaxed);
    if (n >= 20U) return;
    wchar_t* local = nullptr;
    std::size_t size = 0;
    if (_wdupenv_s(&local, &size, L"LOCALAPPDATA") != 0 || local == nullptr) return;
    wchar_t path[MAX_PATH]{};
    const bool ok =
        _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\Anomaly\\MultiHitMini-diag.log", local) >= 0;
    std::free(local);
    if (!ok) return;
    FILE* file = nullptr;
    // ⚠ 一律追加：用 "w" 会把 DiagLine 写的 arm/hook 行覆盖掉（11-29 踩过）
    if (_wfopen_s(&file, path, L"a") != 0 || file == nullptr) return;
    std::fprintf(file,
                 "[%u] b=%p  *(b+0xa8)=0x%llX  local_pawn=0x%llX  mult=%u  match=%d\n", n, b,
                 static_cast<unsigned long long>(causer), static_cast<unsigned long long>(pawn),
                 multiplier, causer == pawn ? 1 : 0);
    std::fclose(file);
}

// ——— detour ———

void* ANOMALY_CALL BurstDetour(void* a, void* b, void* c, void* d, void* e) {
    Context* const context = g_context;
    if (context == nullptr || context->burst_original == nullptr) return nullptr;

    void* const result = context->burst_original(a, b, c, d, e);  // 先按游戏原本的语义走一次

    // ★ 方向过滤：只重放「我自己打出去的」结算。
    //   11-07 实证：burst 里 `mov rbx,[rdx+0xa8]` ⇒ b 是本次结算的施放者对象，*(b+0xa8) 是 Pawn；
    //   敌人打我时 b 是敌方对象 ⇒ own=false ⇒ 原样返回，伤害不放大。
    const bool own = IsOwnHit(b);
    if (context->enabled.load(std::memory_order_relaxed) != 0) {
        DiagBurst(b, CauserPawn(b), LocalPawnNow(),
                  context->multiplier.load(std::memory_order_relaxed));
    }
    if (!(Amplifying() && own)) {
        if (!own && context->enabled.load(std::memory_order_relaxed) != 0) {
            context->skipped_foreign.fetch_add(1U, std::memory_order_relaxed);
        }
        return result;
    }

    // 重放期间持回调租约：热重载/卸载时宿主会等我们退出，不会把代码页从脚下拆掉。
    AnomalyGenerationHandleV1 lease{};
    if (context->hook == nullptr || context->hook->begin_callback == nullptr ||
        context->hook->begin_callback(context->hook->user, context->burst_hook, &lease).code !=
            ANOMALY_STATUS_V1_OK) {
        return result;
    }

    std::uint32_t times = context->multiplier.load(std::memory_order_relaxed);
    if (times < kMinMultiplier) times = kMinMultiplier;
    if (times > kMaxMultiplier) times = kMaxMultiplier;

    const ReplayGuard guard;
    for (std::uint32_t extra = 1U; extra < times; ++extra) {
        context->burst_original(a, b, c, d, e);
    }

    context->bursts.fetch_add(1U, std::memory_order_relaxed);
    context->replays.fetch_add(times - 1U, std::memory_order_relaxed);
    if (context->hook->end_callback != nullptr) {
        context->hook->end_callback(context->hook->user, lease);
    }
    return result;
}

// gate 是 burst 的结算许可判定：返回 0 会让 burst 开头的 `test al,al; jz` 直接退出。
// ⚠ 2026-11-29（游戏 11-27 更新后）：**签名变了** —— 新版 gate 只有 1 个参数，pawn 在 rcx。
//   实证（新 burst 0x1477B9EE0 内部）：
//     `mov rsi,[rdx+0A8h]`（施放者 Pawn）→ `mov rcx,rsi` → `call gate` → `test al,al` → `jz`
//   旧版是 gate(a, pawn, b, c, e) 5 参数、pawn 在第 2 个；现在第 1 个就是 pawn。
// ★ 只有「这一击是我打出去的」（或我们自己的重放）才恒返回 1；
//   敌人打我的那一击原样转发给游戏自己的判定 —— 否则会绕过敌人侧的限制，反而把敌人伤害改强。
void* ANOMALY_CALL GateDetour(void* a, void* causer_pawn, void* b, void* c, void* e) {
    Context* const context = g_context;
    const std::uintptr_t pawn = LocalPawnNow();
    const bool own = pawn != 0 && reinterpret_cast<std::uintptr_t>(causer_pawn) == pawn;
    if (own && (t_replaying ||
                (context != nullptr && context->enabled.load(std::memory_order_relaxed) != 0))) {
        return reinterpret_cast<void*>(static_cast<std::intptr_t>(1));
    }
    if (context != nullptr && context->gate_original != nullptr) {
        return context->gate_original(a, causer_pawn, b, c, e);
    }
    return reinterpret_cast<void*>(static_cast<std::intptr_t>(1));
}

// ——— 读文件 / 取 JSON 里的字符串字段（Profile 与 manifest.json 共用）———

bool ReadFileText(const wchar_t* path, std::string& out) noexcept {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char chunk[8192];
    DWORD read = 0;
    while (out.size() < 512U * 1024U &&
           ReadFile(file, chunk, static_cast<DWORD>(sizeof(chunk)), &read, nullptr) != 0 &&
           read > 0) {
        out.append(chunk, read);
    }
    CloseHandle(file);
    return !out.empty();
}

// 取出 "<key>": "value" 里的 value。只认第一个匹配，够用 —— 这两个文件都是我们自己维护的。
bool JsonStringValue(const std::string& json, const char* key, char* out,
                     const std::size_t cap) noexcept {
    const std::size_t key_at = json.find(std::string("\"") + key + "\"");
    if (key_at == std::string::npos) return false;
    const std::size_t colon = json.find(':', key_at);
    if (colon == std::string::npos) return false;
    const std::size_t begin = json.find('"', colon + 1U);
    if (begin == std::string::npos) return false;
    const std::size_t end = json.find('"', begin + 1U);
    if (end == std::string::npos || end <= begin + 1U) return false;
    const std::size_t length = end - begin - 1U;
    if (length >= cap) return false;
    std::memcpy(out, json.data() + begin + 1U, length);
    out[length] = '\0';
    return true;
}

// 读本插件包里的 manifest.json（与 plugin.dll 同目录）：
//   version     → 面板标题后缀 + 报给宿主的插件版本
//   description → 面板上的提示词
// 读不到就退回编译期默认值，绝不因此影响功能。
void LoadManifestIdentity() noexcept {
    std::snprintf(g_identity.version, sizeof(g_identity.version), "%s", kFallbackVersion);
    std::snprintf(g_identity.hint, sizeof(g_identity.hint), "%s", kFallbackHint);

    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(reinterpret_cast<const void*>(
                               &LoadManifestIdentity)),
                           &self) != 0) {
        wchar_t directory[MAX_PATH]{};
        if (GetModuleFileNameW(self, directory, MAX_PATH) != 0) {
            wchar_t* const slash = std::wcsrchr(directory, L'\\');
            if (slash != nullptr) {
                *slash = L'\0';
                wchar_t manifest[MAX_PATH]{};
                if (_snwprintf_s(manifest, MAX_PATH, _TRUNCATE, L"%ls\\manifest.json", directory) >
                    0) {
                    std::string json;
                    if (ReadFileText(manifest, json)) {
                        JsonStringValue(json, "version", g_identity.version,
                                        sizeof(g_identity.version));
                        JsonStringValue(json, "description", g_identity.hint,
                                        sizeof(g_identity.hint));
                    }
                }
            }
        }
    }
    _snprintf_s(g_identity.title, sizeof(g_identity.title), _TRUNCATE, "%s v%s", kPanelTitle,
                g_identity.version);
}

// ——— 取 pattern，再解析地址 ———

// 在单个 profile 文件里找某个符号的 pattern 文本。任何一步失败都返回 false（降级优于猜测）。
bool PatternInFile(const wchar_t* raw_path, const char* symbol, char* out,
                   const std::size_t cap) noexcept {
    std::string json;
    if (!ReadFileText(raw_path, json)) return false;

    const std::size_t symbol_at = json.find(std::string("\"") + symbol + "\"");
    if (symbol_at == std::string::npos) return false;
    const std::size_t pattern_at = json.find("\"pattern\"", symbol_at);
    if (pattern_at == std::string::npos) return false;
    return JsonStringValue(json.substr(pattern_at), "pattern", out, cap);
}

// 读官方 profile（bundled）里的符号。宿主自己的符号（如 ue5.GWorld）继续走这条。
bool ProfilePattern(const char* symbol, char* out, const std::size_t cap) noexcept {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return false;
    wchar_t* const slash = std::wcsrchr(exe, L'\\');
    if (slash == nullptr) return false;
    *slash = L'\0';

    wchar_t path[MAX_PATH]{};
    if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\Anomaly\\profiles\\nte\\nte-current.json",
                     exe) < 0) {
        return false;
    }
    return PatternInFile(path, symbol, out, cap);
}

// 2026-11-29：multi-hit 的两条 pattern 按宿主自己的层次顺序查找
//   local-override(300) → bundled(100) → **内置兜底**。
//   ⛔ 不许再只认 bundled —— 那正是「写了 profiles-local 也不生效」的根因。
PatternSource FindPattern(const char* symbol, const char* builtin, char* out,
                          const std::size_t cap) noexcept {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        wchar_t* const slash = std::wcsrchr(exe, L'\\');
        if (slash != nullptr) {
            *slash = L'\0';
            struct Candidate final {
                const wchar_t* format;
                PatternSource source;
            };
            const Candidate candidates[] = {
                {L"%ls\\Anomaly\\profiles-local\\nte\\nte-current.json", PatternSource::Local},
                {L"%ls\\Anomaly\\profiles\\nte\\nte-current.json", PatternSource::Bundled},
            };
            for (const Candidate& candidate : candidates) {
                wchar_t path[MAX_PATH]{};
                if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, candidate.format, exe) < 0) continue;
                if (PatternInFile(path, symbol, out, cap)) return candidate.source;
            }
        }
    }
    if (builtin != nullptr && builtin[0] != '\0') {
        std::snprintf(out, cap, "%s", builtin);
        return PatternSource::Builtin;
    }
    return PatternSource::None;
}

std::uintptr_t ResolveSymbol(const Context& context, const char* symbol) noexcept {
    if (context.signature == nullptr || context.signature->resolve == nullptr) return 0;
    char pattern[512]{};
    if (!ProfilePattern(symbol, pattern, sizeof(pattern))) return 0;
    std::uintptr_t address = 0;
    if (context.signature
            ->resolve(context.signature->user, anomaly::sdk::StringView(kModuleName),
                      anomaly::sdk::StringView(kSectionName), anomaly::sdk::StringView(pattern),
                      &address)
            .code != ANOMALY_STATUS_V1_OK ||
        address == 0) {
        return 0;
    }
    return address;
}

// multi-hit 专用：profile 里没有该符号就用内置兜底；两条都走同一套解析。
std::uintptr_t ResolveSymbolBuiltin(const Context& context, const char* symbol,
                                    const char* builtin, PatternSource* out_source) noexcept {
    if (out_source != nullptr) *out_source = PatternSource::None;
    if (context.signature == nullptr || context.signature->resolve == nullptr) return 0;

    char pattern[512]{};
    const PatternSource source = FindPattern(symbol, builtin, pattern, sizeof(pattern));
    if (out_source != nullptr) *out_source = source;
    if (source == PatternSource::None) return 0;

    std::uintptr_t address = 0;
    if (context.signature
            ->resolve(context.signature->user, anomaly::sdk::StringView(kModuleName),
                      anomaly::sdk::StringView(kSectionName), anomaly::sdk::StringView(pattern),
                      &address)
            .code != ANOMALY_STATUS_V1_OK ||
        address == 0) {
        // 注意：source 保留原值 —— 有 pattern 却扫不到 = 特征码失效（与「找不到 pattern」不同）
        return 0;
    }
    return address;
}

// ——— 过程日志（诊断用，测完可删）———
// 目的：确认 hook->create 到底返回什么，以及解析到了哪个地址。
// 每次插件重载后第一次写会清空文件（g_diag_fresh=false）。
bool g_diag_fresh = false;

void DiagLine(const char* fmt, ...) noexcept {
    wchar_t* local = nullptr;
    std::size_t size = 0;
    if (_wdupenv_s(&local, &size, L"LOCALAPPDATA") != 0 || local == nullptr) return;
    wchar_t path[MAX_PATH]{};
    const bool ok =
        _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\Anomaly\\MultiHitMini-diag.log", local) >= 0;
    std::free(local);
    if (!ok) return;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, g_diag_fresh ? L"a" : L"w") != 0 || file == nullptr) return;
    g_diag_fresh = true;
    va_list args;
    va_start(args, fmt);
    std::vfprintf(file, fmt, args);
    va_end(args);
    std::fputc('\n', file);
    std::fclose(file);
}

bool ArmOne(Context& context, const std::uintptr_t target, void* detour, const char* label,
            NativeFn* out_original, AnomalyGenerationHandleV1* out_handle) noexcept {
    AnomalyHookRequestV1 request{sizeof(request)};
    request.kind = ANOMALY_HOOK_V1_FUNCTION;
    request.target = target;
    request.detour = detour;
    request.label = anomaly::sdk::StringView(label);
    std::uintptr_t original = 0;
    const AnomalyStatusV1 status =
        context.hook->create(context.hook->user, &request, &original, out_handle);
    DiagLine("hook create %-18s target=0x%llX code=%u original=0x%llX handle=%llu", label,
             static_cast<unsigned long long>(target), status.code,
             static_cast<unsigned long long>(original),
             static_cast<unsigned long long>(out_handle->id));
    if (status.code != ANOMALY_STATUS_V1_OK || original == 0 || out_handle->id == 0) {
        return false;
    }
    *out_original = reinterpret_cast<NativeFn>(original);
    return true;
}

void Release(Context& context) noexcept {
    if (context.hook == nullptr) return;
    if (context.hook->release != nullptr) {
        if (context.burst_hook.id != 0) context.hook->release(context.hook->user, context.burst_hook);
        if (context.gate_hook.id != 0) context.hook->release(context.hook->user, context.gate_hook);
    }
    context.burst_hook = {};
    context.gate_hook = {};
    context.burst_original = nullptr;
    context.gate_original = nullptr;
    context.gworld_slot = 0;
    context.local_pawn.store(0, std::memory_order_relaxed);
}

void SetStatus(Context& context, const char* text) noexcept {
    std::snprintf(context.status, sizeof(context.status), "%s", text);
}

// GWorld 符号命中在一条 `mov rbx,[rip+disp32]` 上（7 字节）。
// 真正的「全局变量地址」= 指令地址 + 7 + disp32，不是指令地址本身。
// rip-rel32 特征码对 GWorld 没有 addend（Profile 里 addend 缺省为 0），所以这里自己解 disp。
std::uintptr_t GWorldSlotFrom(const std::uintptr_t instruction) noexcept {
    if (instruction == 0) return 0;
    std::int32_t disp = 0;
    if (!ReadValue(reinterpret_cast<const void*>(instruction + kGWorldDispOffset), disp)) return 0;
    return instruction + kGWorldInstrSize + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(disp));
}

// 解析 + 挂钩。失败时保持惰性，把原因留在面板上。
void Arm(Context& context) noexcept {
    // 失败就退避（5s→10s→20s→40s→60s 封顶），成功则不再重试。
    const auto retry_later = [&context]() noexcept {
        context.next_try_ms = GetTickCount64() + context.retry_backoff_ms;
        const std::uint32_t doubled = context.retry_backoff_ms * 2U;
        context.retry_backoff_ms = doubled > 60000U ? 60000U : doubled;
    };
    if (context.hook == nullptr || context.hook->create == nullptr || context.signature == nullptr) {
        SetStatus(context, "等待宿主服务就绪…");
        retry_later();
        return;
    }

    const std::uintptr_t burst =
        ResolveSymbolBuiltin(context, kSymbolBurst, kBuiltinBurst, &context.burst_src);
    if (burst == 0) {
        // 三分类（铁律 108：诊断要能区分不同故障，不许一句话混到底）
        if (context.burst_src == PatternSource::None) {
            SetStatus(context, "未找到特征码：burst 的 profile 与内置 pattern 都不可用");
        } else {
            SetStatus(context, "特征码失效：burst pattern 存在但游戏里扫不中（游戏可能又更新了）");
        }
        retry_later();
        return;
    }
    // gate 可选：新版二进制里旧版的 5 参数节流 gate 已不成立（burst 内既没有 [rbx+0xa8]，
    // 也没有「call → test al,al → jz」的形态）⇒ 找不到就只 hook burst，不猜地址。
    const std::uintptr_t gate =
        ResolveSymbolBuiltin(context, kSymbolGate, kBuiltinGate, &context.gate_src);
    if (gate == 0) {
        context.gate_src = PatternSource::None;
    }
    DiagLine("arm: burst=0x%llX src=%d | gate=0x%llX src=%d | local_pawn=0x%llX",
             static_cast<unsigned long long>(burst), static_cast<int>(context.burst_src),
             static_cast<unsigned long long>(gate), static_cast<int>(context.gate_src),
             static_cast<unsigned long long>(LocalPawnNow()));

    // GWorld 只影响「能不能认出本地 Pawn」＝方向过滤能否生效。
    // 解析失败不阻止挂钩：此时 IsOwnHit 恒 false ⇒ 不放大（fail-safe，绝不放大敌人）。
    context.gworld_slot = GWorldSlotFrom(ResolveSymbol(context, kSymbolGWorld));

    NativeFn burst_original = nullptr;
    NativeFn gate_original = nullptr;
    AnomalyGenerationHandleV1 burst_hook{};
    AnomalyGenerationHandleV1 gate_hook{};
    const bool burst_ok =
        ArmOne(context, burst, reinterpret_cast<void*>(&BurstDetour), "multi-hit-burst",
               &burst_original, &burst_hook);
    // gate 缺失（新版结构不成立）视为跳过，不算失败
    const bool gate_ok =
        (gate == 0) ? true
                    : ArmOne(context, gate, reinterpret_cast<void*>(&GateDetour), "multi-hit-gate",
                             &gate_original, &gate_hook);
    if (!burst_ok || !gate_ok) {
        if (burst_ok && context.hook->release != nullptr) {
            context.hook->release(context.hook->user, burst_hook);
        }
        if (gate_ok && context.hook->release != nullptr) {
            context.hook->release(context.hook->user, gate_hook);
        }
        std::snprintf(context.status, sizeof(context.status),
                      "挂钩失败（burst=0x%llX gate=0x%llX）：函数已定位但 hook 没装上",
                      static_cast<unsigned long long>(burst),
                      static_cast<unsigned long long>(gate));
        retry_later();
        return;
    }

    context.burst_original = burst_original;
    context.gate_original = gate_original;
    context.burst_hook = burst_hook;
    context.gate_hook = gate_hook;
    context.next_try_ms = ~0ULL;   // 成功：不再重试
    context.retry_backoff_ms = 5000U;
    // 状态里带上特征码来源：B/P/L 分别表示内置兜底 / 官方 profile / 本地覆盖
    const auto tag = [](const PatternSource s) -> char {
        switch (s) {
            case PatternSource::Local:
                return 'L';
            case PatternSource::Bundled:
                return 'P';
            case PatternSource::Builtin:
                return 'B';
            default:
                return '-';
        }
    };
    if (gate == 0) {
        std::snprintf(context.status, sizeof(context.status),
                      "已就绪（burst=0x%llX 未 hook gate ｜ 特征码=%c）",
                      static_cast<unsigned long long>(burst), tag(context.burst_src));
    } else {
        std::snprintf(context.status, sizeof(context.status),
                      "已就绪（burst=0x%llX gate=0x%llX ｜ 特征码=%c/%c）",
                      static_cast<unsigned long long>(burst),
                      static_cast<unsigned long long>(gate), tag(context.burst_src),
                      tag(context.gate_src));
    }
}

// ——— 配置持久化：只有两个键 ———

bool ConfigPath(wchar_t* out, const std::size_t cap) noexcept {
    wchar_t* local = nullptr;
    std::size_t size = 0;
    if (_wdupenv_s(&local, &size, L"LOCALAPPDATA") != 0 || local == nullptr) return false;
    const bool ok =
        _snwprintf_s(out, cap, _TRUNCATE, L"%ls\\Anomaly\\MultiHitMini.cfg", local) >= 0;
    std::free(local);
    return ok;
}

void LoadConfig(Context& context) noexcept {
    wchar_t path[MAX_PATH]{};
    if (!ConfigPath(path, MAX_PATH)) return;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"rb") != 0 || file == nullptr) return;

    char line[128];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        std::uint32_t mult = 0;
        int enabled = 0;
        if (sscanf_s(line, "mult=%u", &mult) == 1) {
            if (mult < kMinMultiplier) mult = kMinMultiplier;
            if (mult > kMaxMultiplier) mult = kMaxMultiplier;
            context.multiplier.store(mult, std::memory_order_relaxed);
        } else if (sscanf_s(line, "enabled=%d", &enabled) == 1) {
            context.enabled.store(enabled != 0 ? 1 : 0, std::memory_order_relaxed);
        }
    }
    std::fclose(file);
}

void SaveConfig(const Context& context) noexcept {
    wchar_t path[MAX_PATH]{};
    if (!ConfigPath(path, MAX_PATH)) return;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"wb") != 0 || file == nullptr) return;
    std::fprintf(file, "enabled=%d\nmult=%u\n", context.enabled.load(std::memory_order_relaxed),
                 static_cast<unsigned>(context.multiplier.load(std::memory_order_relaxed)));
    std::fclose(file);
}

// ——— 插件生命周期 ———

AnomalyStatusV1 ANOMALY_CALL Load(const AnomalyHostApiV1* host, void** plugin_context) {
    if (host == nullptr || plugin_context == nullptr) {
        return {ANOMALY_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    }
    Context* const context = new (std::nothrow) Context();
    if (context == nullptr) return {ANOMALY_STATUS_V1_FAILED, 0, {nullptr, 0}};

    g_diag_fresh = false;   // 每次重载后第一行日志会清空诊断文件

    context->host = host;
    const anomaly::sdk::Host service_host(host);
    context->ui = service_host
                      .Query<AnomalyUiServiceV1>(ANOMALY_UI_SERVICE_V1_ID,
                                                 ANOMALY_UI_SERVICE_V1_VERSION)
                      .get();
    context->hook = service_host
                        .Query<AnomalyHookServiceV1>(ANOMALY_HOOK_SERVICE_V1_ID,
                                                     ANOMALY_HOOK_SERVICE_V1_VERSION)
                        .get();
    context->signature = service_host
                             .Query<AnomalySignatureServiceV1>(ANOMALY_SIGNATURE_SERVICE_V1_ID,
                                                               ANOMALY_SIGNATURE_SERVICE_V1_VERSION)
                             .get();
    LoadConfig(*context);

    g_context = context;
    *plugin_context = context;
    return anomaly::sdk::Ok();
}

AnomalyStatusV1 ANOMALY_CALL Start(void* plugin_context) {
    auto* context = static_cast<Context*>(plugin_context);
    if (context == nullptr) return anomaly::sdk::Ok();
    Arm(*context);
    return anomaly::sdk::Ok();
}

AnomalyStatusV1 ANOMALY_CALL Stop(void* plugin_context, std::uint32_t /*deadline_milliseconds*/) {
    auto* context = static_cast<Context*>(plugin_context);
    if (context != nullptr) Release(*context);
    return anomaly::sdk::Ok();
}

void ANOMALY_CALL Unload(void* plugin_context) {
    auto* context = static_cast<Context*>(plugin_context);
    if (context == nullptr) return;
    SaveConfig(*context);
    Release(*context);
    if (g_context == context) g_context = nullptr;
    delete context;
}

void ANOMALY_CALL Update(void* plugin_context, double /*delta_seconds*/) {
    auto* context = static_cast<Context*>(plugin_context);
    if (context == nullptr) return;

    // ★ 每帧刷新本地 Pawn（方向过滤的唯一依据）。纯只读，不调用宿主服务。
    //   detour 里不能做这条链（可能在别的线程/重入），所以缓存到这里。
    if (context->gworld_slot != 0) {
        context->local_pawn.store(ResolveLocalPawn(context->gworld_slot),
                                  std::memory_order_relaxed);
    }

    if (context->burst_original != nullptr && context->gate_original != nullptr) {
        const bool has_pawn = context->local_pawn.load(std::memory_order_relaxed) != 0;
        std::snprintf(context->status, sizeof(context->status),
                      "%s   放大 %llu 次 / 追加结算 %llu 次 / 跳过敌方 %llu 次",
                      has_pawn ? "已就绪" : "已就绪（未认出角色：不会放大，站到游戏里即可）",
                      static_cast<unsigned long long>(context->bursts.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(context->replays.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(
                          context->skipped_foreign.load(std::memory_order_relaxed)));
        return;
    }
    const std::uint64_t now = GetTickCount64();
    if (now < context->next_try_ms) return;
    Arm(*context);   // Arm 自己设置下次重试时间：成功则不再重试，失败按退避翻倍
}

void ANOMALY_CALL Draw(void* plugin_context, const AnomalyUiServiceV1* ui) {
    auto* context = static_cast<Context*>(plugin_context);
    if (context == nullptr || ui == nullptr || ui->checkbox == nullptr || ui->text == nullptr ||
        ui->input_uint32 == nullptr) {
        return;
    }
    const anomaly::sdk::UiWindow window(ui, g_identity.title, &context->window_open);
    if (!window) return;

    int enabled = context->enabled.load(std::memory_order_relaxed);
    if (ui->checkbox(ui->user, anomaly::sdk::StringView(kEnableLabel), &enabled) != 0) {
        context->enabled.store(enabled != 0 ? 1 : 0, std::memory_order_relaxed);
        SaveConfig(*context);
    }

    std::uint32_t multiplier = context->multiplier.load(std::memory_order_relaxed);
    if (ui->input_uint32(ui->user, anomaly::sdk::StringView(kMultiplierLabel), &multiplier, 1U,
                         10U) != 0) {
        if (multiplier < kMinMultiplier) multiplier = kMinMultiplier;
        if (multiplier > kMaxMultiplier) multiplier = kMaxMultiplier;
        context->multiplier.store(multiplier, std::memory_order_relaxed);
        SaveConfig(*context);
    }

    ui->text(ui->user, anomaly::sdk::StringView(g_identity.hint));
    ui->text(ui->user, anomaly::sdk::StringView(context->status));
}

}  // namespace

ANOMALY_SDK_EXPORT AnomalyStatusV1 ANOMALY_CALL
AnomalyPluginEntryV1(AnomalyPluginDescriptorV1* descriptor) {
    if (descriptor == nullptr || descriptor->struct_size < sizeof(AnomalyPluginDescriptorV1)) {
        return {ANOMALY_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    }
    LoadManifestIdentity();  // 版本号与提示词的唯一来源；读不到则退回编译期默认值
    descriptor->api_major = ANOMALY_PLUGIN_API_V1_MAJOR;
    descriptor->api_minor = ANOMALY_PLUGIN_API_V1_MINOR;
    descriptor->id = anomaly::sdk::StringView(kPluginId);
    descriptor->name = anomaly::sdk::StringView(kPanelTitle);
    descriptor->author = anomaly::sdk::StringView("ZhengFeng");
    descriptor->version = anomaly::sdk::StringView(g_identity.version);
    descriptor->on_load = &Load;
    descriptor->on_start = &Start;
    descriptor->on_stop = &Stop;
    descriptor->on_unload = &Unload;
    descriptor->on_update = &Update;
    descriptor->on_draw = &Draw;
    return anomaly::sdk::Ok();
}
