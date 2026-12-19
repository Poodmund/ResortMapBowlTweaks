// SPDX-License-Identifier: 0BSD
// Ski-E-O ResortMapViewTweaks v1.4.0
// Customises bowl centreline strokes and name labels in the Resort Map view.

#include <Windows.h>
#include <MinHook.h>
#include <Mod/CppUserModBase.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FString.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <initializer_list>
#include <atomic>
#include <cctype>
#include <limits>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <mutex>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <optional>
#include <functional>
#include <utility>
#include <cwctype>

namespace {

// Native function addresses are resolved by scanning executable code at runtime.
// The scan never interprets a non-unique or missing pattern as a valid address.
struct ResolvedNativeFunctions {
    std::uintptr_t generator = 0;
    std::uintptr_t paintLine = 0;
    std::uintptr_t installMapStrokes = 0;
    std::uintptr_t fullMapRebuild = 0;
    std::uintptr_t addMapLabel = 0;
};
ResolvedNativeFunctions g_nativeFunctions{};

// Executable code spans of skieogame.exe, captured during signature resolution.
struct CodeSpan { const std::uint8_t* start; std::size_t length; };
std::vector<CodeSpan> g_codeSpans;
std::uintptr_t g_moduleBase = 0;

// Settings-menu spinner styling (CL9750). When the game's Settings panels
// create a USpinnerOptionRow, they copy two non-reflected palette flags from
// the menu and then run a native style helper that builds the blue (title
// screen) or gold (in-game) carousel styles. The Lua UI calls into this DLL so
// its inserted spinners receive exactly the same treatment.
constexpr std::size_t kSpinnerPaletteFlagOffset = 0x1a10;  // USkiComboBoxString
constexpr std::size_t kSpinnerRowFlagOffset = 0x1f90;      // USpinnerOptionRow
constexpr std::size_t kSpinnerRowMinimumSize = 0x1f98;
using SpinnerStyleFn = void(__fastcall*)(std::uintptr_t spinner);
SpinnerStyleFn g_spinnerStyle = nullptr;
RC::Unreal::UClass* g_spinnerRowClass = nullptr;
std::atomic<unsigned int> g_spinnerStyleCalls{0};

constexpr int kMaxSourceRecords = 512;
// CL9750 geometry record (144 bytes): shape +0x00, points TArray +0x18,
// closed flag +0x28, label-anchor FVector +0x30 (new in CL9750), name FText +0x48.
// CL8239 used a 120-byte record with the name FText at +0x30.
constexpr std::size_t kSourceRecordBytes = 144;
constexpr std::size_t kSourceRecordNameOffset = 0x48;
constexpr std::size_t kSourceContextBytes = 192; // read by generator through +176
// Native map-widget fields (CL9750; each moved +8 from CL8239).
constexpr std::uintptr_t kMapLabelCanvasOffset = 0x520;   // CL8239: 0x518
constexpr std::uintptr_t kMapStrokeLayerOffset = 0x528;   // CL8239: 0x520
constexpr std::uintptr_t kMapPlacedLabelsOffset = 0x538;  // CL8239: 0x530
constexpr int kMaxCenterlineBowlPoints = 512;
constexpr int kCenterlineSlices = 32;

std::atomic<unsigned int> g_mapCalls{0};

// Dashed strokes use the game's native map-line painter.
// Default: 7 Slate-local units of ink, followed by 15 units of space.
enum class StrokeStyle { Solid, Dashed, Hidden };
enum class TextStyle { Default, Inverted, WhitePlate };
std::atomic<TextStyle> g_textStyle{TextStyle::Default};
// These FLinearColor values correspond to gamma-corrected sRGB values.
// The user-facing INI uses ordinary #RRGGBB hex RGB, NOT linear floats.
std::array<float, 4> g_lightColor{0.863157f, 0.799103f, 0.658375f, 1.f}; // #EFE7D4
std::array<float, 4> g_darkColor{0.019382f, 0.019382f, 0.024158f, 1.f}; // #26262B
std::string g_lightHex = "#EFE7D4";
std::string g_darkHex = "#26262B";
std::filesystem::path g_modDirectory;
std::atomic<bool> g_debugEnabled{false}; // Never write logs unless INI debug=true.
// Use native geometry IDs for bowl labels by default. Name matching is
// available as an alternate mode when id_label_style=false.
bool g_idLabelStyleEnabled = true;
std::atomic<unsigned int> g_idLabelStylePasses{0};
std::atomic<unsigned int> g_labelPasses{0};
std::atomic<unsigned int> g_hiddenStrokeCalls{0};
std::mutex g_plateMutex;
std::unordered_map<std::uintptr_t, std::uintptr_t> g_platedTextBlocks; // TextBlock -> the inner UBorder
std::atomic<std::uintptr_t> g_plateCanvas{0};
std::atomic<std::uintptr_t> g_activeLabelCanvas{0}; // Map label panel for pre-attachment hook.
// Capture only during a native full-map rebuild, and release immediately
// after the ID styling pass. These indexes come from game-supplied UWidgets;
// native placement handles are never dereferenced as pointers.
std::atomic<bool> g_captureMapAttachments{false};
std::mutex g_mapAttachmentMutex;
std::unordered_map<std::uint32_t, std::uintptr_t> g_mapAttachmentByObjectIndex;
std::atomic<unsigned int> g_preparedLabelCount{0};

// Bowl names are read only when name-based identification is selected.
// Native ID mode does not require name scanning or text-based identification.
std::mutex g_bowlNamesMutex;
std::unordered_set<std::wstring> g_bowlNames;
std::atomic<unsigned int> g_bowlNamesUpdates{0};
// Defer hiding installed strokes until native label positioning is complete.
// The full-map rebuild hook also styles labels that are generated late.
using FullMapRebuildFn = double(__fastcall*)(std::uintptr_t,
                                             std::uintptr_t,
                                             std::uintptr_t);
FullMapRebuildFn g_originalFullMapRebuild = nullptr;
void* g_fullMapRebuildAddress = nullptr;
// The map-label attachment helper captures live widget identities for
// ID matching, or applies preliminary text styling in name-matching mode.
using AddMapLabelFn = std::uintptr_t(__fastcall*)(std::uintptr_t panel, std::uintptr_t child);
AddMapLabelFn g_originalAddMapLabel = nullptr;
void* g_addMapLabelAddress = nullptr;
using InstallMapStrokesFn = std::uintptr_t(__fastcall*)(std::uintptr_t mapWidget,
                                                        std::uintptr_t generatedStrokes);
InstallMapStrokesFn g_originalInstallMapStrokes = nullptr;
void* g_installMapStrokesAddress = nullptr;
RC::Unreal::UClass* g_textBlockClass = nullptr;
RC::Unreal::UClass* g_panelWidgetClass = nullptr;
RC::Unreal::UClass* g_userWidgetClass = nullptr;
RC::Unreal::UClass* g_richTextBlockClass = nullptr;
RC::Unreal::UClass* g_canvasPanelClass = nullptr;
RC::Unreal::UClass* g_canvasSlotClass = nullptr;
RC::Unreal::UClass* g_borderClass = nullptr;
RC::Unreal::UClass* g_contentWidgetClass = nullptr;
RC::Unreal::UFunction* g_getParentFn = nullptr;
RC::Unreal::UFunction* g_canvasAddChildFn = nullptr;
RC::Unreal::UFunction* g_borderSetContentFn = nullptr;
RC::Unreal::UFunction* g_borderSetBrushFn = nullptr;
RC::Unreal::UFunction* g_borderSetPaddingFn = nullptr;
RC::Unreal::UFunction* g_contentSetContentFn = nullptr;
RC::Unreal::UFunction* g_panelRemoveChildFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetLayoutFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetAutoSizeFn = nullptr;
RC::Unreal::UFunction* g_canvasSlotSetZOrderFn = nullptr;
RC::Unreal::UFunction* g_setFontFn = nullptr;
RC::Unreal::UFunction* g_setColorFn = nullptr;
RC::Unreal::UFunction* g_getChildrenCountFn = nullptr;
RC::Unreal::UFunction* g_getChildAtFn = nullptr;

// Engine (UMG/Slate) layouts used by label styling. They are read from the
// game's reflection data at startup instead of being hard-coded, and label
// styling stays off unless every lookup and parameter-size check passes.
struct EngineLayout {
    bool ready = false;
    std::size_t userWidgetTree = 0;     // UUserWidget::WidgetTree
    std::size_t widgetTreeRoot = 0;     // UWidgetTree::RootWidget
    std::size_t widgetSlot = 0;         // UWidget::Slot
    std::size_t slotLayout = 0;         // UCanvasPanelSlot::LayoutData
    std::size_t slotLayoutSize = 0;
    std::size_t slotAutoSize = 0;       // UCanvasPanelSlot::bAutoSize
    std::size_t slotZOrder = 0;         // UCanvasPanelSlot::ZOrder
    std::size_t fontSize = 0;           // FSlateFontInfo
    std::size_t fontOutlineSize = 0;    // Font.OutlineSettings.OutlineSize
    std::size_t fontOutlineColor = 0;   // Font.OutlineSettings.OutlineColor
    std::size_t brushSize = 0;          // FSlateBrush
    std::size_t brushTintColor = 0;     // Brush.TintColor.SpecifiedColor
    std::size_t brushTintRule = 0;      // Brush.TintColor.ColorUseRule
    std::size_t brushDrawAs = 0;        // Brush.DrawAs
    std::size_t brushCornerRadii = 0;   // Brush.OutlineSettings.CornerRadii
    std::size_t brushCornerRadiiSize = 0;
    std::size_t brushOutlineWidth = 0;  // Brush.OutlineSettings.Width
};
EngineLayout g_layout{};
std::atomic<StrokeStyle> g_strokeStyle{StrokeStyle::Dashed};
std::atomic<bool> g_namesAlongTrail{false}; // trail_name_position
std::atomic<double> g_dashLength{7.0};
std::atomic<double> g_gapLength{15.0};
constexpr int kMaximumDashesPerStroke = 256;
std::array<std::atomic<std::uint64_t>, 8> g_bowlIndexBits{};
std::atomic<std::uintptr_t> g_mapStrokeLayer{0};
std::atomic<unsigned int> g_dashedStrokes{0};

// Parameters 1-5 are integer/pointer ABI slots. Parameters 6-7 are floats
// and live in stack slots under the Win64 calling convention. The original
// line painter is called via the MinHook trampoline with the same arguments.
using PaintLineFn = void(__fastcall*)(std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, std::uintptr_t,
                                       std::uintptr_t, float, float, unsigned char);
PaintLineFn g_originalPaintLine = nullptr;
void* g_paintLineAddress = nullptr;

struct Vector2D { double x, y; };
static_assert(sizeof(Vector2D) == 16);

void publish_bowl_indices(const std::array<std::uint64_t, 8>& bits) {
    for (std::size_t i = 0; i < bits.size(); ++i) {
        g_bowlIndexBits[i].store(bits[i], std::memory_order_release);
    }
}

bool index_is_replaced_bowl(std::int32_t index) {
    if (index < 0 || index >= kMaxSourceRecords) return false;
    return (g_bowlIndexBits[static_cast<std::size_t>(index) / 64].load(
                std::memory_order_acquire) &
            (1ULL << (static_cast<std::size_t>(index) % 64))) != 0;
}

// Native geometry-generator ABI: four arguments. Do not reuse this
// function type for other native entry points.
using GeneratorFn = unsigned char(__fastcall*)(std::uintptr_t mapWidget,
                                                std::uintptr_t sourceContext,
                                                unsigned char rebuildMode,
                                                std::uintptr_t output);

GeneratorFn g_original = nullptr;
void* g_hookAddress = nullptr;
std::mutex g_logMutex;

struct ArrayHeader {
    std::uintptr_t data;
    std::int32_t num;
    std::int32_t max;
};
static_assert(sizeof(ArrayHeader) == 16);

struct Vector3D {
    double x, y, z;
};
static_assert(sizeof(Vector3D) == 24);

// Use a separate SEH-only helper to avoid unwinding C++ objects through __try.
bool safe_copy(void* dst, const void* src, std::size_t byteCount) noexcept {
    if (!dst || !src) return false;
    __try {
        std::memcpy(dst, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template<class T>
bool read_at(std::uintptr_t address, T& out) noexcept {
    if (address == 0) return false;
    return safe_copy(&out, reinterpret_cast<const void*>(address), sizeof(T));
}

void dll_location_anchor() { volatile int n = 1; (void)n; }
std::filesystem::path resolve_mod_folder() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&dll_location_anchor), &mod)) return {};
    wchar_t filename[32768]{};
    const DWORD n = GetModuleFileNameW(mod, filename, 32768);
    if (n == 0 || n >= 32768) return {};
    // mods/ResortMapViewTweaks/dlls/main.dll -> mods/ResortMapViewTweaks/
    return std::filesystem::path(filename).parent_path().parent_path();
}

std::filesystem::path output_path(const wchar_t* filename) {
    if (g_modDirectory.empty()) g_modDirectory = resolve_mod_folder();
    if (g_modDirectory.empty()) return {};
    const auto folder = g_modDirectory / L"logs";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) return {};
    return folder / filename;
}

void write_status(const std::string& message) {
    if (!g_debugEnabled.load(std::memory_order_relaxed)) return;
    const auto path = output_path(L"ResortMapViewTweaks.log");
    if (path.empty()) return;
    std::lock_guard<std::mutex> guard(g_logMutex);
    std::ofstream out(path, std::ios::app);
    if (out) out << message << '\n';
}

bool is_executable_address(const void* ptr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
    const DWORD basicProtection = mbi.Protect & 0xff;
    return basicProtection == PAGE_EXECUTE || basicProtection == PAGE_EXECUTE_READ ||
           basicProtection == PAGE_EXECUTE_READWRITE || basicProtection == PAGE_EXECUTE_WRITECOPY;
}

// Find functions in executable PE code sections only. RIP-relative addresses
// and branch destinations are wildcarded. Data layouts are checked separately.
struct SignatureByte { std::uint8_t value; bool wildcard; };

bool parse_code_signature(const char* pattern, std::vector<SignatureByte>& result) {
    if (!pattern) return false;
    std::istringstream in(pattern);
    std::string token;
    const auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    while (in >> token) {
        if (token == "??") {
            result.push_back({0, true});
        } else if (token.size() == 2) {
            const int hi = nibble(token[0]);
            const int lo = nibble(token[1]);
            if (hi < 0 || lo < 0) return false;
            result.push_back({static_cast<std::uint8_t>((hi << 4) | lo), false});
        } else {
            return false;
        }
    }
    return result.size() >= 16 && !result.front().wildcard;
}

// Require one executable-code match across all sections. Use memchr to
// locate the signature's first byte, then verify the full byte pattern.
bool resolve_unique_signature(const char* name, const char* pattern,
                              const std::vector<CodeSpan>& spans,
                              std::uintptr_t moduleBase, std::uintptr_t& address) {
    std::vector<SignatureByte> signature;
    if (!parse_code_signature(pattern, signature)) {
        write_status(std::string("ERROR: Invalid signature: ") + name);
        return false;
    }
    unsigned matches = 0;
    const std::uint8_t* located = nullptr;
    for (const auto& span : spans) {
        if (span.length < signature.size()) continue;
        const auto* cursor = span.start;
        const auto* last = span.start + (span.length - signature.size());
        while (cursor <= last) {
            const auto bytesRemaining = static_cast<std::size_t>(last - cursor) + 1;
            const auto* at = static_cast<const std::uint8_t*>(
                std::memchr(cursor, signature.front().value, bytesRemaining));
            if (!at) break;
            bool matched = true;
            for (std::size_t i = 1; i < signature.size(); ++i) {
                if (!signature[i].wildcard && at[i] != signature[i].value) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                ++matches;
                located = at;
                if (matches > 1) break;
            }
            cursor = at + 1;
        }
        if (matches > 1) break;
    }
    if (matches != 1 || !is_executable_address(located)) {
        write_status(std::string("ERROR: Signature ") + name +
                     " did not resolve uniquely/executably; matches=" +
                     std::to_string(matches) + ". No hooks installed.");
        return false;
    }
    address = reinterpret_cast<std::uintptr_t>(located);
    write_status(std::string("Resolved ") + name + " at RVA=0x" + [&]() {
        std::ostringstream ss;
        ss << std::hex << (address - moduleBase);
        return ss.str();
    }());
    return true;
}

// Check instruction evidence for required offsets and record strides before
// installing hooks. A passing result is not a complete ABI/layout guarantee;
// compiler changes can reject a compatible build or miss other layout changes.
bool validate_native_layout_evidence(const ResolvedNativeFunctions& f) {
    int passed = 0;
    const auto require = [&](const char* name, std::uintptr_t address,
                             std::size_t window,
                             std::initializer_list<std::uint8_t> bytes) -> bool {
        if (!address || bytes.size() < 3 || window > 0x2000) return false;
        std::vector<std::uint8_t> code(window);
        if (!safe_copy(code.data(), reinterpret_cast<const void*>(address), code.size()) ||
            std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) == code.end()) {
            write_status(std::string("ERROR: Native layout evidence missing: ") + name +
                         ". No hooks installed; please recheck this game update.");
            return false;
        }
        ++passed;
        return true;
    };
    // Geometry source records: table offset, stride, points, and closed flag.
    // Stride 144 = lea rcx,[rax+rax*8]; shl rcx,4.
    if (!require("source_context+0x70", f.generator, 0x580, {0x4C,0x8D,0x6B,0x70}) ||
        !require("geometry_stride_144", f.generator, 0x580,
                 {0x48,0x8D,0x0C,0xC0,0x8B,0x46,0x08,0x48,0xC1,0xE1,0x04}) ||
        !require("geometry_points+0x18", f.generator, 0x580, {0x49,0x8B,0x7D,0x18}) ||
        !require("geometry_closed+0x28", f.generator, 0x580, {0x41,0x80,0x7D,0x28,0x00}))
        return false;
    // Map rebuild: label canvas, placement records, geometry stride and name field.
    if (!require("LabelCanvas+0x520", f.fullMapRebuild, 0x380, {0x49,0x8B,0x8D,0x20,0x05,0x00,0x00}) ||
        !require("placement_array+0x538", f.fullMapRebuild, 0x380, {0x4D,0x8D,0x8D,0x38,0x05,0x00,0x00}) ||
        !require("placement_stride_104", f.fullMapRebuild, 0x380, {0xB9,0x68,0x00,0x00,0x00}) ||
        !require("rebuild_geometry_stride_144", f.fullMapRebuild, 0x380,
                 {0x48,0x8D,0x0C,0xC0,0x48,0x03,0xC9}) ||
        // lea rax,[rbx+8]; lea rcx,[rbx+0x48] -> FText::ToString on each record.
        !require("geometry_name+0x48", f.fullMapRebuild, 0x1000,
                 {0x48,0x8D,0x43,0x08,0x48,0x8D,0x4B,0x48}))
        return false;
    // Map stroke installer and painter: stroke layer and record layout.
    if (!require("StrokeLayer+0x528", f.installMapStrokes, 0x240, {0x49,0x8B,0x8F,0x28,0x05,0x00,0x00}) ||
        !require("installed_stroke_stride_72", f.installMapStrokes, 0x240, {0x48,0x83,0xC7,0x48}) ||
        !require("stroke_array+0x328", f.paintLine, 0x900, {0x48,0x8D,0x99,0x28,0x03,0x00,0x00}))
        return false;
    write_status("LAYOUT native instruction evidence passed " +
                 std::to_string(passed) + "/12 checks (not a full ABI guarantee).");
    return true;
}

bool resolve_native_functions(ResolvedNativeFunctions& functions) {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) {
        write_status("ERROR: Unable to determine executable name.");
        return false;
    }
    if (_wcsicmp(std::filesystem::path(exePath).filename().c_str(),
                 L"skieogame.exe") != 0) {
        write_status("ERROR: This DLL targets skieogame.exe only.");
        return false;
    }
    const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew < 0 || dos->e_lfanew > 4096) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.NumberOfSections == 0 ||
        nt->FileHeader.NumberOfSections > 96) return false;
    const auto imageSize = static_cast<std::size_t>(nt->OptionalHeader.SizeOfImage);
    const auto* firstSection = IMAGE_FIRST_SECTION(nt);
    if (reinterpret_cast<const std::uint8_t*>(firstSection + nt->FileHeader.NumberOfSections) - base >
        nt->OptionalHeader.SizeOfHeaders) return false;
    std::vector<CodeSpan> spans;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = firstSection[i];
        if (!(s.Characteristics & IMAGE_SCN_CNT_CODE) ||
            !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) ||
            s.VirtualAddress >= imageSize) continue;
        const std::size_t length = std::min<std::size_t>(
            s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData,
            imageSize - s.VirtualAddress);
        if (length >= 64) spans.push_back({base + s.VirtualAddress, length});
    }
    if (spans.empty()) {
        write_status("ERROR: Executable code sections not found.");
        return false;
    }
    // Kept for the optional Settings-spinner style helper, which is resolved
    // independently so that its absence never affects the map hooks.
    g_codeSpans = spans;
    g_moduleBase = reinterpret_cast<std::uintptr_t>(base);
    // Patterns for supported native entry points. All must resolve uniquely,
    // including functions unused by the selected display settings.
    struct Target { const char* name; const char* signature; std::uintptr_t* output; };
    const Target targets[] = {
        {"bowl_geometry_generator",
         "40 55 53 56 57 41 54 41 56 41 57 48 8D AC 24 70 FD FF FF "
         "48 81 EC 90 03 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 "
         "E0 01 00 00 48 8B 01 4D 8B E1 4C 89 4D 10 45 0F B6 F8 44 88 44 24 40",
         &functions.generator},
        {"map_stroke_painter",
         "4C 8B DC 55 53 56 57 41 56 49 8D 6B C1 48 81 EC C0 00 00 00 "
         "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 EF 41 83 79 08 02 49 8B F9 "
         "49 8B D8 44 8B F2 48 8B F1",
         &functions.paintLine},
        {"map_stroke_installer",
         "48 89 54 24 10 48 89 4C 24 08 53 55 56 57 41 54 41 55 41 56 "
         "41 57 48 83 EC 58 48 8D 99 48 05 00 00 4C 8B F2 83 7B 0C 00 "
         "4C 8D 63 0C 8B 53 08 4C 8B F9 48 8B 0B",
         &functions.installMapStrokes},
        {"full_map_rebuild",
         "4C 8B DC 55 49 8D AB 28 FB FF FF 48 81 EC D0 05 00 00 "
         "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 F0 03 00 00 49 89 7B E8 "
         "48 8B FA 4D 89 6B D8 4C 8B E9 4D 89 7B C8 45 33 FF",
         &functions.fullMapRebuild},
        {"label_canvas_attachment",
         "45 33 C0 E9 08 00 00 00 CC CC CC CC CC CC CC CC "
         "40 55 56 57 48 83 EC 60 49 8B E8 48 8B F2 48 8B F9 48 85 D2 "
         "0F 84 ?? ?? ?? ?? 80 B9 88 01 00 00 00",
         &functions.addMapLabel},
    };
    for (const auto& t : targets) {
        if (!resolve_unique_signature(t.name, t.signature, spans,
                                      reinterpret_cast<std::uintptr_t>(base), *t.output))
            return false;
    }
    if (!validate_native_layout_evidence(functions)) return false;
    write_status("All native signatures and layout checks passed. PE timestamp=" +
                 std::to_string(nt->FileHeader.TimeDateStamp) +
                 ", image size=" + std::to_string(imageSize));
    // Verified build: CL9963 (CL9750 was TimeDateStamp=2392827625, image size=192655360;
    // CL8239 was TimeDateStamp=2061847679, image size=190664704).
    if (nt->FileHeader.TimeDateStamp != 3845363019U || imageSize != 192782336U) {
        write_status("WARNING: Updated/unverified game build: instruction evidence passed, "
                     "but native layouts, UMG fields and hook ABI are not fully proven.");
    }
    return true;
}

// Optional: resolve the native spinner style helper used by the Settings
// panels. Failure only leaves inserted Settings spinners with Lua styling.
void resolve_spinner_style_helper() {
    if (g_codeSpans.empty()) return;
    std::uintptr_t address = 0;
    if (!resolve_unique_signature("spinner_style_helper",
            "48 89 5C 24 18 55 56 57 48 8D AC 24 B0 ED FF FF B8 50 13 00 00 "
            "E8 ?? ?? ?? ?? 48 2B E0 48 8B F9 0F 29 B4 24 40 13 00 00",
            g_codeSpans, g_moduleBase, address)) {
        write_status("WARNING: Settings spinner style helper not found; "
                     "inserted spinners keep Lua-copied styling.");
        return;
    }
    // cmp byte ptr [rdi+0x1a10],1 -> the palette flag selects blue or gold.
    std::array<std::uint8_t, 0x80> code{};
    static constexpr std::uint8_t kPaletteCheck[] = {0x80,0xBF,0x10,0x1A,0x00,0x00,0x01};
    if (!safe_copy(code.data(), reinterpret_cast<const void*>(address), code.size()) ||
        std::search(code.begin(), code.end(), std::begin(kPaletteCheck),
                    std::end(kPaletteCheck)) == code.end()) {
        write_status("WARNING: Spinner palette-flag evidence missing; native spinner styling disabled.");
        return;
    }
    g_spinnerRowClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.SpinnerOptionRow"));
    if (!g_spinnerRowClass ||
        static_cast<std::size_t>(g_spinnerRowClass->GetPropertiesSize()) < kSpinnerRowMinimumSize) {
        write_status("WARNING: SpinnerOptionRow class missing or smaller than expected; "
                     "native spinner styling disabled.");
        g_spinnerRowClass = nullptr;
        return;
    }
    g_spinnerStyle = reinterpret_cast<SpinnerStyleFn>(address);
    write_status("Settings spinner style helper ready.");
}

bool call_spinner_style(std::uintptr_t spinner) noexcept {
    __try {
        g_spinnerStyle(spinner);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Lua: ResortMapViewTweaks_StyleSpinner(spinnerAddress, referenceAddress) -> bool
// Both arguments come from UObject:GetAddress() on live widgets. Each must be
// exactly a USpinnerOptionRow; the reference is the panel's own vanilla row.
int lua_style_spinner(const RC::LuaMadeSimple::Lua& lua) {
    bool ok = false;
    std::string reason = "unavailable";
    if (lua.get_stack_size() >= 2 && lua.is_integer() && lua.is_integer(2)) {
        const auto spinner = static_cast<std::uintptr_t>(lua.get_integer());
        const auto reference = static_cast<std::uintptr_t>(lua.get_integer());
        const auto expected = reinterpret_cast<std::uintptr_t>(g_spinnerRowClass);
        std::uintptr_t spinnerClass = 0, referenceClass = 0;
        std::uint8_t palette = 0xFF, rowFlag = 0xFF;
        if (!g_spinnerStyle || !expected) {
            reason = "helper_unavailable";
        } else if (!spinner || !reference || spinner == reference ||
                   !read_at(spinner + 0x10, spinnerClass) ||
                   !read_at(reference + 0x10, referenceClass) ||
                   spinnerClass != expected || referenceClass != expected) {
            reason = "not_spinner_rows";
        } else if (!read_at(reference + kSpinnerPaletteFlagOffset, palette) ||
                   !read_at(reference + kSpinnerRowFlagOffset, rowFlag) ||
                   palette > 1 || rowFlag > 1) {
            reason = "reference_flags_invalid";
        } else if (!safe_copy(reinterpret_cast<void*>(spinner + kSpinnerPaletteFlagOffset),
                              &palette, sizeof(palette)) ||
                   !safe_copy(reinterpret_cast<void*>(spinner + kSpinnerRowFlagOffset),
                              &rowFlag, sizeof(rowFlag))) {
            reason = "flag_write_failed";
        } else if (!call_spinner_style(spinner)) {
            reason = "style_helper_exception";
        } else {
            ok = true;
            reason = "styled";
        }
        const auto call = g_spinnerStyleCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call <= 16) {
            write_status("Settings spinner style " + std::to_string(call) + ": " + reason +
                         " palette=" + std::to_string(palette) +
                         " row_flag=" + std::to_string(rowFlag));
        }
    }
    lua.set_bool(ok);
    return 1;
}

const char* line_style_name(StrokeStyle style) {
    switch (style) {
    case StrokeStyle::Solid: return "solid";
    case StrokeStyle::Dashed: return "dashed";
    case StrokeStyle::Hidden: return "hidden";
    }
    return "unknown";
}

std::string lower_trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The colour values in the INI are sRGB hex (#RRGGBB). UMG's FLinearColor
// components are linear, so convert through the standard sRGB transfer curve.
// Hex values must NOT be truncated at '#' during INI comment parsing.
bool parse_hex_rgb(std::string input, std::array<float, 4>& output) {
    input = lower_trim(input);
    if (!input.empty() && input[0] == '#') input.erase(0, 1);
    if (input.size() != 6) return false;
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    std::array<float, 4> linear{0.f, 0.f, 0.f, 1.f};
    for (int i = 0; i < 3; ++i) {
        const int a = digit(input[2 * i]);
        const int b = digit(input[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        const float srgb = static_cast<float>(16 * a + b) / 255.f;
        linear[static_cast<std::size_t>(i)] = srgb <= 0.04045f
            ? srgb / 12.92f
            : std::pow((srgb + 0.055f) / 1.055f, 2.4f);
    }
    output = linear;
    return true;
}

// A default configuration is written once to the mod directory. CREATE_NEW
// prevents a subsequent launch from overwriting user settings. Missing or
// unwritable configuration files do not stop the mod from using its defaults.
constexpr char kDefaultSettingsIni[] = R"INI(; ResortMapViewTweaks settings
; Generated automatically if missing. Apply visual changes in Settings > Interface.
; Other settings require a game restart.

[ResortMap]

; Diagnostic logging (creates logs/ only when enabled).
debug = false

; Match bowl labels to live map widgets using native geometry identifiers.
id_label_style = true

; Bowl centreline strokes: dashed, solid, hidden.
lines = dashed

; Used when lines = dashed (dash: 3-30, gap: 4-60).
dash_length = 7
gap_length = 15

; Bowl label appearance: default, inverted, box.
; default: dark text with a light outline.
; inverted: light text with a dark outline.
; box: dark text on a light panel with a dark border.
trail_name_text = default

; Position of all trail names: default, along trail.
; along trail: piste-map style, rotated onto the trail with a gap in the line.
trail_name_position = default

; Label colours as sRGB hexadecimal values (#RRGGBB).
light_color = #EFE7D4
dark_color = #26262B
)INI";

enum class DefaultIniStatus { AlreadyExists, Created, Failed };

DefaultIniStatus create_default_ini_if_missing(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
            ? DefaultIniStatus::AlreadyExists : DefaultIniStatus::Failed;
    }
    DWORD written = 0;
    constexpr DWORD expected = static_cast<DWORD>(sizeof(kDefaultSettingsIni) - 1);
    const BOOL wrote = WriteFile(file, kDefaultSettingsIni, expected, &written, nullptr);
    CloseHandle(file);
    if (!wrote || written != expected) {
        // The file was created by this call; do not leave a partial template.
        DeleteFileW(path.c_str());
        return DefaultIniStatus::Failed;
    }
    return DefaultIniStatus::Created;
}

// One INI reader for startup and live reload, following the same rules as the
// Lua Settings UI: ';' starts a comment anywhere on a line, '#' only at the
// start of a line (so #RRGGBB colours survive), keys are read before any
// section header or inside [ResortMap], and the last assignment wins.
using IniEntries = std::unordered_map<std::string, std::string>;

bool read_ini_entries(const std::filesystem::path& path, IniEntries& entries) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::string line;
    std::size_t total = 0;
    bool inSection = true;
    while (std::getline(input, line)) {
        total += line.size() + 1;
        if (line.size() > 8192 || total > 262144) return false;
        const auto comment = line.find(';');
        if (comment != std::string::npos) line.resize(comment);
        line = lower_trim(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[') {
            if (line.size() >= 2 && line.back() == ']')
                inSection = lower_trim(line.substr(1, line.size() - 2)) == "resortmap";
            continue;
        }
        if (!inSection) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = lower_trim(line.substr(0, eq));
        if (key.empty() || !std::all_of(key.begin(), key.end(), [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }))
            continue;
        entries[key] = lower_trim(line.substr(eq + 1));
    }
    return !input.bad();
}

const std::string* ini_value(const IniEntries& entries, const char* key) {
    const auto found = entries.find(key);
    return found == entries.end() ? nullptr : &found->second;
}

std::optional<bool> parse_flag(const std::string& value) {
    if (value == "true" || value == "1" || value == "yes") return true;
    if (value == "false" || value == "0" || value == "no") return false;
    return std::nullopt;
}

std::optional<StrokeStyle> parse_stroke_style(const std::string& value) {
    if (value == "dashed") return StrokeStyle::Dashed;
    if (value == "solid") return StrokeStyle::Solid;
    if (value == "hidden") return StrokeStyle::Hidden;
    return std::nullopt;
}

std::optional<TextStyle> parse_text_style(const std::string& value) {
    if (value == "default" || value == "yellow") return TextStyle::Default;
    if (value == "inverted") return TextStyle::Inverted;
    if (value == "box") return TextStyle::WhitePlate;
    return std::nullopt;
}

// True when trail names are drawn along their trail.
std::optional<bool> parse_name_position(const std::string& value) {
    if (value == "default") return false;
    if (value == "along trail") return true;
    return std::nullopt;
}

// The whole value must be a finite number within range (so "7abc" is invalid).
std::optional<double> parse_length(const std::string& value, double low, double high) {
    try {
        std::size_t used = 0;
        const double number = std::stod(value, &used);
        if (used != value.size() || !std::isfinite(number) ||
            number < low || number > high) return std::nullopt;
        return number;
    } catch (...) {
        return std::nullopt;
    }
}

constexpr double kDashMin = 3.0, kDashMax = 30.0, kGapMin = 4.0, kGapMax = 60.0;

// Load all settings at startup. The five UI-controlled visual options are
// subsequently reloaded before Resort Map rebuilds if the INI changes.
void load_mod_settings() {
    g_strokeStyle = StrokeStyle::Dashed;
    g_dashLength = 7.0;
    g_gapLength = 15.0;
    g_textStyle = TextStyle::Default;
    g_namesAlongTrail = false;
    g_lightColor = {0.863157f, 0.799103f, 0.658375f, 1.f};
    g_darkColor = {0.019382f, 0.019382f, 0.024158f, 1.f};
    g_lightHex = "#EFE7D4";
    g_darkHex = "#26262B";
    g_debugEnabled.store(false, std::memory_order_relaxed);
    g_idLabelStyleEnabled = true;
    g_modDirectory = resolve_mod_folder();
    if (g_modDirectory.empty()) {
        write_status("WARNING: Cannot locate mod folder; defaults used.");
        return;
    }
    const auto path = g_modDirectory / L"ResortMapViewTweaks.ini";
    // Before v1.4.0 the mod was called ResortMapBowlTweaks. Carry its settings
    // over on first run if the old folder is still there; never overwrite.
    {
        std::error_code error;
        std::filesystem::copy_file(g_modDirectory.parent_path() / L"ResortMapBowlTweaks" /
                                       L"ResortMapBowlTweaks.ini",
                                   path, std::filesystem::copy_options::skip_existing, error);
    }
    const auto iniStatus = create_default_ini_if_missing(path);
    IniEntries entries;
    if (!read_ini_entries(path, entries)) {
        write_status("WARNING: Cannot read or create " + path.string() +
                     "; compiled defaults used.");
        return;
    }
    // Read debug first. Do not create the logs folder, open a log file, or
    // write anything unless it is enabled.
    if (const auto* debug = ini_value(entries, "debug"))
        g_debugEnabled.store(parse_flag(*debug).value_or(false), std::memory_order_relaxed);
    if (g_debugEnabled.load(std::memory_order_relaxed)) {
        const auto logPath = output_path(L"ResortMapViewTweaks.log");
        if (!logPath.empty()) {
            std::lock_guard<std::mutex> guard(g_logMutex);
            std::ofstream reset(logPath, std::ios::trunc);
            if (reset) reset << "ResortMapViewTweaks 1.4.0\n";
        }
        if (iniStatus == DefaultIniStatus::Created)
            write_status("Created default INI: " + path.string());
    }
    const auto warn = [](const char* key, const std::string& value, const char* expected) {
        write_status(std::string("WARNING: Invalid ") + key + " value: " + value +
                     " (expected " + expected + ")");
    };
    if (const auto* v = ini_value(entries, "id_label_style")) {
        if (const auto flag = parse_flag(*v)) g_idLabelStyleEnabled = *flag;
        else warn("id_label_style", *v, "true or false");
    }
    if (const auto* v = ini_value(entries, "lines")) {
        if (const auto style = parse_stroke_style(*v)) g_strokeStyle = *style;
        else warn("lines", *v, "dashed, solid or hidden");
    }
    if (const auto* v = ini_value(entries, "trail_name_text")) {
        if (const auto style = parse_text_style(*v)) g_textStyle = *style;
        else warn("trail_name_text", *v, "default, inverted or box");
    }
    if (const auto* v = ini_value(entries, "trail_name_position")) {
        if (const auto along = parse_name_position(*v)) g_namesAlongTrail = *along;
        else warn("trail_name_position", *v, "default or along trail");
    }
    if (const auto* v = ini_value(entries, "dash_length")) {
        if (const auto n = parse_length(*v, kDashMin, kDashMax)) g_dashLength = *n;
        else warn("dash_length", *v, "a number from 3 to 30");
    }
    if (const auto* v = ini_value(entries, "gap_length")) {
        if (const auto n = parse_length(*v, kGapMin, kGapMax)) g_gapLength = *n;
        else warn("gap_length", *v, "a number from 4 to 60");
    }
    for (const char* key : {"light_color", "light_colour", "dark_color", "dark_colour"}) {
        const auto* v = ini_value(entries, key);
        if (!v) continue;
        std::array<float, 4> parsed{};
        if (!parse_hex_rgb(*v, parsed)) {
            warn(key, *v, "#RRGGBB");
        } else if (key[0] == 'l') {
            g_lightColor = parsed;
            g_lightHex = *v;
        } else {
            g_darkColor = parsed;
            g_darkHex = *v;
        }
    }
    write_status("INI file: " + path.string());
    write_status(std::string("Settings: lines=") + line_style_name(g_strokeStyle) +
                 ", dash=" + std::to_string(g_dashLength) +
                 ", gap=" + std::to_string(g_gapLength) +
                 ", trail_name_text=" +
                 (g_textStyle == TextStyle::Inverted ? "inverted" :
                  g_textStyle == TextStyle::WhitePlate ? "box" : "default") +
                 ", trail_name_position=" + (g_namesAlongTrail ? "along trail" : "default") +
                 ", light_color=" + g_lightHex + ", dark_color=" + g_darkHex +
                 ", id_label_style=" + (g_idLabelStyleEnabled ? "true" : "false") +
                 ", debug=" + (g_debugEnabled.load() ? "true" : "false"));
}

// Only the five Interface-menu appearance controls are live-reloaded.
// The native map rebuild/generator entrypoints are the reload boundary;
// no background filesystem polling or writes occur here.
std::mutex g_visualReloadMutex;
std::filesystem::file_time_type g_visualIniTimestamp{};
std::uintmax_t g_visualIniBytes = 0;
bool g_visualIniStampValid = false;

bool current_ini_stamp(std::filesystem::file_time_type& timestamp,
                       std::uintmax_t& bytes) {
    if (g_modDirectory.empty()) return false;
    const auto path = g_modDirectory / L"ResortMapViewTweaks.ini";
    std::error_code error;
    timestamp = std::filesystem::last_write_time(path, error);
    if (error) return false;
    bytes = std::filesystem::file_size(path, error);
    return !error && bytes > 0 && bytes <= 262144;
}

// Read into a local snapshot. Never publish half-written or invalid UI values:
// all UI options must be present and valid, so a truncated INI cannot
// partially change the live map. Only trail_name_position may be missing:
// INI files written before v1.4.0 do not have it. Renaming the INI during an Apply is harmless:
// a temporarily missing file simply gets retried on the next map rebuild.
bool read_visual_settings(StrokeStyle& stroke, double& dash, double& gap,
                          TextStyle& textStyle, bool& namesAlongTrail) {
    IniEntries entries;
    if (!read_ini_entries(g_modDirectory / L"ResortMapViewTweaks.ini", entries)) return false;
    const auto* lines = ini_value(entries, "lines");
    const auto* text = ini_value(entries, "trail_name_text");
    const auto* dashText = ini_value(entries, "dash_length");
    const auto* gapText = ini_value(entries, "gap_length");
    if (!lines || !text || !dashText || !gapText) return false;
    const auto parsedStroke = parse_stroke_style(*lines);
    const auto parsedText = parse_text_style(*text);
    const auto parsedDash = parse_length(*dashText, kDashMin, kDashMax);
    const auto parsedGap = parse_length(*gapText, kGapMin, kGapMax);
    const auto* position = ini_value(entries, "trail_name_position");
    const auto parsedPosition = position ? parse_name_position(*position)
                                         : std::optional<bool>(false);
    if (!parsedStroke || !parsedText || !parsedDash || !parsedGap || !parsedPosition)
        return false;
    namesAlongTrail = *parsedPosition;
    stroke = *parsedStroke;
    textStyle = *parsedText;
    dash = *parsedDash;
    gap = *parsedGap;
    return true;
}

void reload_visual_settings_if_changed() {
    if (g_modDirectory.empty()) return;
    std::lock_guard<std::mutex> lock(g_visualReloadMutex);
    std::filesystem::file_time_type timestamp{};
    std::uintmax_t bytes = 0;
    if (!current_ini_stamp(timestamp, bytes)) return;
    if (g_visualIniStampValid && timestamp == g_visualIniTimestamp &&
        bytes == g_visualIniBytes) return;

    StrokeStyle stroke{};
    TextStyle textStyle{};
    double dash = 0.0, gap = 0.0;
    bool namesAlongTrail = false;
    if (!read_visual_settings(stroke, dash, gap, textStyle, namesAlongTrail)) {
        write_status("CONFIG_RELOAD: rejected incomplete or invalid INI; keeping active styles.");
        return;
    }
    // Confirm the same complete file is still at this path after parsing.
    std::filesystem::file_time_type verifiedTimestamp{};
    std::uintmax_t verifiedBytes = 0;
    if (!current_ini_stamp(verifiedTimestamp, verifiedBytes) ||
        timestamp != verifiedTimestamp || bytes != verifiedBytes) return;
    const bool changed = (g_strokeStyle.load() != stroke ||
        g_textStyle.load() != textStyle ||
        g_namesAlongTrail.load() != namesAlongTrail ||
        g_dashLength.load() != dash || g_gapLength.load() != gap);
    g_strokeStyle.store(stroke, std::memory_order_release);
    g_dashLength.store(dash, std::memory_order_release);
    g_gapLength.store(gap, std::memory_order_release);
    g_textStyle.store(textStyle, std::memory_order_release);
    g_namesAlongTrail.store(namesAlongTrail, std::memory_order_release);
    g_visualIniTimestamp = timestamp;
    g_visualIniBytes = bytes;
    g_visualIniStampValid = true;
    if (changed) {
        write_status(std::string("CONFIG_RELOAD: lines=") + line_style_name(stroke) +
            ", dash=" + std::to_string(dash) + ", gap=" + std::to_string(gap) +
            ", label=" + (textStyle == TextStyle::Default ? "default" :
                            textStyle == TextStyle::Inverted ? "inverted" : "box") +
            ", names=" + (namesAlongTrail ? "along trail" : "default"));
    }
}

// The paint helper receives a pointer into the live UResortMapViewStrokeLayer's
// 72-byte records. Verify the entire relationship instead of treating an
// arbitrary pointer as a stroke record. It also prevents affecting other UI.
bool try_painted_map_record(std::uintptr_t colorPtr, std::int32_t& index) {
    const auto layer = g_mapStrokeLayer.load(std::memory_order_acquire);
    if (!layer || !colorPtr) return false;
    ArrayHeader strokes{};
    if (!read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 1 ||
        strokes.num > 16384 || strokes.max < strokes.num) return false;
    if (colorPtr < strokes.data + 32) return false;
    const std::uintptr_t offset = colorPtr - strokes.data - 32;
    if (offset % 72 != 0 || offset / 72 >= static_cast<std::size_t>(strokes.num))
        return false;
    return read_at(colorPtr + 24, index); // record +0x38
}

// The game draws closed trails dashed (record +0x3C): it splits the line
// itself and calls the painter once per dash. Since CL9963 at the latest that
// includes trails closed for the season or outside opening hours.
bool painted_record_is_closed(std::uintptr_t colorPtr) {
    std::uint8_t dashed = 0;
    return read_at(colorPtr + 28, dashed) && dashed == 1; // record +0x3C
}

// Space left in a trail's line for its name: a rectangle centred on (cx, cy)
// and aligned to the unit vector (ux, uy), in the same 2-D map coordinates as
// the strokes. Placement, ticking and painting all run on the game thread.
struct NameGap { double cx, cy, ux, uy, halfLength, halfHeight; };
std::unordered_map<std::int32_t, NameGap> g_nameGaps; // by source-record index
bool g_nameGapsShown = false; // false while the game hides the label canvas

bool inside_gap(const NameGap& gap, double x, double y, double margin) {
    const double dx = x - gap.cx, dy = y - gap.cy;
    return std::abs(dx * gap.ux + dy * gap.uy) <= gap.halfLength + margin &&
           std::abs(dy * gap.ux - dx * gap.uy) <= gap.halfHeight + margin;
}

// Split a polyline into the parts outside a name gap.
std::vector<std::vector<Vector2D>> path_outside_gap(const std::vector<Vector2D>& path,
                                                    const NameGap& gap) {
    std::vector<std::vector<Vector2D>> pieces;
    std::vector<Vector2D> piece;
    const auto flush = [&]() {
        if (piece.size() >= 2) pieces.push_back(piece);
        piece.clear();
    };
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double dx = a.x - gap.cx, dy = a.y - gap.cy;
        const double start[2] = {dx * gap.ux + dy * gap.uy, dy * gap.ux - dx * gap.uy};
        const double delta[2] = {(b.x - a.x) * gap.ux + (b.y - a.y) * gap.uy,
                                 (b.y - a.y) * gap.ux - (b.x - a.x) * gap.uy};
        const double half[2] = {gap.halfLength, gap.halfHeight};
        double enter = 0.0, leave = 1.0; // part of this segment inside the gap
        for (int axis = 0; axis < 2; ++axis) {
            if (std::abs(delta[axis]) < 1e-9) {
                if (std::abs(start[axis]) >= half[axis]) leave = -1.0;
                continue;
            }
            double t0 = (-half[axis] - start[axis]) / delta[axis];
            double t1 = (half[axis] - start[axis]) / delta[axis];
            if (t0 > t1) std::swap(t0, t1);
            enter = std::max(enter, t0);
            leave = std::min(leave, t1);
        }
        const auto at = [&](double t) -> Vector2D {
            return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        };
        const bool crosses = enter < leave;
        if (piece.empty() && (!crosses || enter > 0.0)) piece.push_back(a);
        if (!crosses) {
            piece.push_back(b);
            continue;
        }
        if (enter > 0.0) piece.push_back(at(enter));
        flush();
        if (leave < 1.0) {
            piece.push_back(at(leave));
            piece.push_back(b);
        }
    }
    flush();
    return pieces;
}

// Split a line into the configured dashes and draw each with `paint`. Points
// are 2-D map-local coordinates after native projection, so dash/gap lengths
// do not depend on the stored 3-D path or the camera direction.
template<class Paint>
int paint_dashes(const std::vector<Vector2D>& path, const Paint& paint) {
    double length = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i)
        length += std::hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y);
    if (!std::isfinite(length) || length < 1.0) {
        paint(path);
        return 1;
    }
    // Capture a consistent length pair for this paint call.
    const double configuredDash = g_dashLength.load(std::memory_order_acquire);
    const double configuredGap = g_gapLength.load(std::memory_order_acquire);
    // Bound drawing cost when viewing a very large map at extreme zoom.
    const double scale = std::max(1.0, length /
        (kMaximumDashesPerStroke * (configuredDash + configuredGap)));
    const double dash = configuredDash * scale;
    const double period = (configuredDash + configuredGap) * scale;
    std::vector<Vector2D> segment;
    segment.reserve(path.size() + 2);
    int emitted = 0;
    const auto flush = [&]() {
        if (segment.size() >= 2) {
            paint(segment);
            ++emitted;
        }
        segment.clear();
    };
    double phase = 0.0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Vector2D a = path[i - 1], b = path[i];
        const double len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 1e-8) continue;
        double pos = 0.0;
        while (pos < len - 1e-8) {
            const bool ink = phase < dash - 1e-8;
            const double boundary = ink ? dash : period;
            const double step = std::min(len - pos, boundary - phase);
            if (step <= 1e-8) {
                phase = ink ? dash : 0.0;
                if (ink) flush();
                continue;
            }
            if (ink) {
                const auto lerp = [&](double along) -> Vector2D {
                    const double t = along / len;
                    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
                };
                if (segment.empty()) segment.push_back(lerp(pos));
                segment.push_back(lerp(pos + step));
            }
            pos += step;
            phase += step;
            if (phase >= dash - 1e-8 && phase < period - 1e-8) {
                if (ink) flush();
            }
            if (phase >= period - 1e-8) phase = 0.0;
        }
    }
    flush();
    if (emitted == 0) paint(path);
    return emitted;
}

// Every part of a line is drawn through the *original* game painter. Each
// original call owns only its stack TArray view, as in the game's own code.
void __fastcall hooked_paint_line(std::uintptr_t elementList,
                                  std::uintptr_t layerId,
                                  std::uintptr_t geometry,
                                  std::uintptr_t pointArray,
                                  std::uintptr_t colorPtr,
                                  float thickness, float opacity,
                                  unsigned char highlight) {
    if (!g_originalPaintLine) return;
    const auto original = [&]() {
        g_originalPaintLine(elementList, layerId, geometry, pointArray,
                            colorPtr, thickness, opacity, highlight);
    };
    const StrokeStyle style = g_strokeStyle;
    const bool haveGaps = g_nameGapsShown && !g_nameGaps.empty();
    std::int32_t sourceIndex = -1;
    if ((style == StrokeStyle::Solid && !haveGaps) ||
        !try_painted_map_record(colorPtr, sourceIndex)) {
        original();
        return;
    }
    const bool bowl = index_is_replaced_bowl(sourceIndex);
    if (bowl && style == StrokeStyle::Hidden) {
        // Secondary safety net; the generated bowl stroke point arrays are
        // also blanked before they reach the map painter.
        return;
    }
    const NameGap* gap = nullptr;
    if (haveGaps) {
        const auto found = g_nameGaps.find(sourceIndex);
        if (found != g_nameGaps.end()) gap = &found->second;
    }
    // Closed trails already arrive as the game's own dashes; do not dash them
    // again. Leave special end-cap elements alone in dashed mode.
    const bool dashed = bowl && style == StrokeStyle::Dashed &&
                        !painted_record_is_closed(colorPtr) && thickness < 12.0f;
    if (!gap && !dashed) {
        original();
        return;
    }

    ArrayHeader points{};
    if (!read_at(pointArray, points) || points.num < 2 || points.num > 4096 ||
        points.max < points.num || !points.data) {
        original();
        return;
    }
    std::vector<Vector2D> path(static_cast<std::size_t>(points.num));
    if (!safe_copy(path.data(), reinterpret_cast<const void*>(points.data),
                   path.size() * sizeof(Vector2D)) ||
        !std::all_of(path.begin(), path.end(), [](const Vector2D& p) {
            return std::isfinite(p.x) && std::isfinite(p.y) &&
                   std::abs(p.x) <= 1e9 && std::abs(p.y) <= 1e9; })) {
        original();
        return;
    }
    const auto paint = [&](const std::vector<Vector2D>& part) {
        ArrayHeader view{reinterpret_cast<std::uintptr_t>(part.data()),
                         static_cast<std::int32_t>(part.size()),
                         static_cast<std::int32_t>(part.size())};
        g_originalPaintLine(elementList, layerId, geometry,
            reinterpret_cast<std::uintptr_t>(&view), colorPtr,
            thickness, opacity, highlight);
    };
    std::vector<std::vector<Vector2D>> pieces;
    if (gap) pieces = path_outside_gap(path, *gap);
    else pieces.push_back(std::move(path));
    int emitted = 0;
    for (const auto& piece : pieces) {
        if (dashed) emitted += paint_dashes(piece, paint);
        else paint(piece);
    }
    if (!dashed) return;
    const auto count = g_dashedStrokes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8) {
        write_status("Dashed map stroke " + std::to_string(count) +
                     ": source_index=" + std::to_string(sourceIndex) +
                     ", dash_elements=" + std::to_string(emitted) +
                     ", path_points=" + std::to_string(points.num));
    }
}

// The difficulty symbols along a trail are drawn separately from its line.
// Leave out those that would sit under a trail name.
using PaintSymbolFn = void(__fastcall*)(std::uintptr_t context, const Vector2D* position,
                                        float radius, const float* color, std::int32_t layer);
PaintSymbolFn g_originalPaintSymbol = nullptr;
void* g_paintSymbolAddress = nullptr;

void __fastcall hooked_paint_symbol(std::uintptr_t context, const Vector2D* position,
                                    float radius, const float* color, std::int32_t layer) {
    if (g_nameGapsShown && position) {
        // A fixed margin, so a symbol's outer and inner discs go together.
        constexpr double kSymbolMargin = 6.0;
        for (const auto& [index, gap] : g_nameGaps)
            if (inside_gap(gap, position->x, position->y, kSymbolMargin)) return;
    }
    g_originalPaintSymbol(context, position, radius, color, layer);
}

// Expected UTextBlock and FSlateFontInfo layout for the supported build:
// TextBlock.Font = +0x1E8; Font.OutlineSettings = +0x10;
// OutlineSettings.OutlineColor = +0x10; OutlineSize = +0x00.
// Prefer invoking reflected UMG setters over modifying the live widget.
struct SlateColorParam {
    float r, g, b, a;
    std::uint8_t colorUseRule = 0; // UseColor_Specified
    std::uint8_t pad[3]{};
};
static_assert(sizeof(SlateColorParam) == 20);

// Get the displayed string, without copying FText's opaque engine-owned
// reference-counted representation. FText::ToFString is supplied by UE4SS.
// A bounded copy protects against unexpectedly long/malformed name fields.
std::wstring ftext_to_label_name(const RC::Unreal::FText* text) {
    if (!text) return {};
    const auto& value = text->ToFString();
    const auto* chars = *value;
    if (!chars) return {};
    std::size_t len = 0;
    while (len < 256 && chars[len] != L'\0') ++len;
    if (len == 0 || len == 256) return {};
    std::wstring name(chars, len);
    // Normalize case and surrounding whitespace, not punctuation: avoid
    // accidentally matching two different trail names.
    const auto ws = [](wchar_t c) { return std::iswspace(static_cast<wint_t>(c)) != 0; };
    while (!name.empty() && ws(name.front())) name.erase(name.begin());
    while (!name.empty() && ws(name.back())) name.pop_back();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    return name;
}

// The supported geometry record stores its name FText at kSourceRecordNameOffset.
// Collect ALL bowls, independently of the line-visibility configuration.
// We only attempt FText conversion after verifying shape, closed flag, and
// a sane polygon point count. If no names can be read, custom styling is skipped.
void refresh_bowl_names(std::uintptr_t sourceContext) {
    if (!sourceContext) return;
    ArrayHeader source{};
    if (!read_at(sourceContext + 112, source) || !source.data ||
        source.num <= 0 || source.num > kMaxSourceRecords || source.max < source.num)
        return;
    std::unordered_set<std::wstring> collected;
    int bowlCount = 0, unreadable = 0;
    for (int i = 0; i < source.num; ++i) {
        const auto record = source.data + static_cast<std::size_t>(i) * kSourceRecordBytes;
        std::uint8_t shape = 0, closed = 0;
        ArrayHeader points{};
        if (!read_at(record, shape) || !read_at(record + 40, closed) ||
            !read_at(record + 24, points)) continue;
        if (shape != 0 || closed != 1 || points.num < 8 ||
            points.num > kMaxCenterlineBowlPoints || points.max < points.num || !points.data)
            continue;
        ++bowlCount;
        // The game owns this FText for the duration of the synchronous call.
        const auto* nameText = reinterpret_cast<const RC::Unreal::FText*>(record + kSourceRecordNameOffset);
        const auto name = ftext_to_label_name(nameText);
        if (name.empty()) ++unreadable;
        else collected.emplace(name);
    }
    const auto uniqueNameCount = collected.size();
    {
        std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
        g_bowlNames.swap(collected);
    }
    const auto update = g_bowlNamesUpdates.fetch_add(1, std::memory_order_relaxed) + 1;
    if (update <= 4) {
        write_status("Bowl name scan " + std::to_string(update) +
                     ": closed_bowls=" + std::to_string(bowlCount) +
                     ", unique_names=" + std::to_string(uniqueNameCount) +
                     ", unreadable=" + std::to_string(unreadable));
    }
}

// 'default' uses dark text with a light outline; 'inverted' uses light
// text with a dark outline. Only identified bowl TextBlocks are modified.
// Copy a TextBlock's current Font (FSlateFontInfo) into a parameter buffer.
// The buffer is only passed to the reflected SetFont, which copies it properly.
bool copy_text_font(RC::Unreal::UObject* widget, std::vector<std::byte>& font) {
    if (!widget || !g_layout.ready) return false;
    const auto* original = widget->GetValuePtrByPropertyNameInChain<void>(STR("Font"));
    if (!original) return false;
    font.assign(g_layout.fontSize, std::byte{0});
    return safe_copy(font.data(), original, font.size());
}

void set_text_style(RC::Unreal::UObject* widget, std::vector<std::byte>& font,
                    const std::array<float, 4>& fill) {
    SlateColorParam colour{fill[0], fill[1], fill[2], fill[3], 0, {0,0,0}};
    widget->ProcessEvent(g_setFontFn, font.data());
    widget->ProcessEvent(g_setColorFn, &colour);
}

// Dark glyphs with no outline, used inside box plates.
bool apply_plain_dark_text(RC::Unreal::UObject* widget) {
    if (!g_setFontFn || !g_setColorFn) return false;
    std::vector<std::byte> font;
    if (!copy_text_font(widget, font)) return false;
    const std::int32_t noOutline = 0;
    std::memcpy(font.data() + g_layout.fontOutlineSize, &noOutline, sizeof(noOutline));
    set_text_style(widget, font, g_darkColor);
    return true;
}

bool apply_outlined_map_text(std::uintptr_t ptr, bool inverted) {
    if (!ptr || !g_textBlockClass || !g_setFontFn || !g_setColorFn) return false;
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(ptr);
    if (!widget->IsA(g_textBlockClass)) return false;

    std::vector<std::byte> font;
    if (!copy_text_font(widget, font)) return false;
    std::int32_t outlineSize = 0;
    std::memcpy(&outlineSize, font.data() + g_layout.fontOutlineSize, sizeof(outlineSize));
    if (outlineSize < 0 || outlineSize > 16) return false;
    outlineSize = std::max(outlineSize, 2);
    std::memcpy(font.data() + g_layout.fontOutlineSize, &outlineSize, sizeof(outlineSize));
    const auto& outline = inverted ? g_darkColor : g_lightColor;
    std::memcpy(font.data() + g_layout.fontOutlineColor, outline.data(), sizeof(float) * 4);
    set_text_style(widget, font, inverted ? g_lightColor : g_darkColor);
    return true;
}

// Use the game's own UMG Border layout primitive, as with the resort's
// rectangular location-name plates. The bowl TextBlock becomes a descendant
// of the plate, not a detached sibling. The external CanvasPanelSlot remains
// associated with the whole plate, so map transforms affect them together.
// Dark outer border (1px), light inner plate and dark glyphs.
struct LinearColorParam { float r, g, b, a; };
struct MarginParam { float left, top, right, bottom; };
static_assert(sizeof(MarginParam) == 16);
struct CanvasAddChildParams {
    RC::Unreal::UObject* content;
    RC::Unreal::UObject* result;
};
static_assert(sizeof(CanvasAddChildParams) == 16);
struct RemoveChildParams {
    RC::Unreal::UObject* content;
    std::uint8_t result;
    std::uint8_t padding[7]{};
};
static_assert(sizeof(RemoveChildParams) == 16);

RC::Unreal::UObject* create_plate_widget(RC::Unreal::UClass* klass,
                                          RC::Unreal::UObject* outer) {
    if (!klass || !outer) return nullptr;
    RC::Unreal::FStaticConstructObjectParameters params{klass, outer};
    return RC::Unreal::UObjectGlobals::StaticConstructObject(params);
}

// FSlateBrush offsets confirmed by the game object's reflected layout.
// RoundedBox with zero corner radii renders a filled square rectangle;
// two concentric borders implement a thin dark edge without relying on
// potentially platform-specific SlateBrushOutlineSettings behaviour.
bool set_plate_brush(RC::Unreal::UObject* border, bool black) {
    if (!border || !g_borderSetBrushFn || !g_layout.ready) return false;
    const auto* original = border->GetValuePtrByPropertyNameInChain<void>(STR("Background"));
    if (!original) return false;
    std::vector<std::byte> brush(g_layout.brushSize);
    if (!safe_copy(brush.data(), original, brush.size())) return false;
    brush[g_layout.brushDrawAs] = std::byte{4}; // ESlateBrushDrawType::RoundedBox
    const auto& rgb = black ? g_darkColor : g_lightColor;
    const LinearColorParam tint{rgb[0], rgb[1], rgb[2], rgb[3]};
    std::memcpy(brush.data() + g_layout.brushTintColor, &tint, sizeof(tint));
    brush[g_layout.brushTintRule] = std::byte{0}; // ESlateColorStylingMode::UseColor_Specified
    std::memset(brush.data() + g_layout.brushCornerRadii, 0, g_layout.brushCornerRadiiSize); // square corners
    const float noExtraOutline = 0.f;
    std::memcpy(brush.data() + g_layout.brushOutlineWidth, &noExtraOutline, sizeof(noExtraOutline));
    border->ProcessEvent(g_borderSetBrushFn, brush.data());
    return true;
}

struct BoxResult {
    bool success = false;
    std::string method;
    std::string failure;
};

// Used for both UBorder::SetContent and UContentWidget::SetContent.
bool set_content_checked(RC::Unreal::UObject* host, RC::Unreal::UFunction* fn,
                         RC::Unreal::UObject* content) {
    if (!host || !fn) return false;
    CanvasAddChildParams args{content, nullptr};
    host->ProcessEvent(fn, &args);
    return args.result != nullptr;
}

BoxResult apply_boxed_map_text(RC::Unreal::UObject* textWidget) {
    BoxResult result{};
    if (!textWidget || !g_layout.ready || !g_borderClass || !g_getParentFn ||
        !g_borderSetContentFn || !g_borderSetBrushFn ||
        !g_borderSetPaddingFn || !g_setFontFn || !g_setColorFn ||
        !g_contentWidgetClass || !g_contentSetContentFn) {
        result.failure = "reflection_missing";
        return result;
    }
    const auto labelAddress = reinterpret_cast<std::uintptr_t>(textWidget);
    std::uintptr_t cachedInnerBorder = 0;
    {
        std::lock_guard<std::mutex> lock(g_plateMutex);
        const auto found = g_platedTextBlocks.find(labelAddress);
        if (found != g_platedTextBlocks.end()) cachedInnerBorder = found->second;
    }
    // An existing bowl widget can have its font reset when the map refreshes.
    // Only trust a cached box if its actual parent still matches the exact
    // UBorder we created. This also guards against recycled UObject addresses.
    if (cachedInnerBorder) {
        RC::Unreal::UObject* currentParent = nullptr;
        textWidget->ProcessEvent(g_getParentFn, &currentParent);
        if (reinterpret_cast<std::uintptr_t>(currentParent) == cachedInnerBorder &&
            currentParent->IsA(g_borderClass)) {
            if (!apply_plain_dark_text(textWidget)) {
                result.failure = "cached_font_unavailable";
                return result;
            }
            result.success = true;
            result.method = "already_wrapped";
            return result;
        }
        std::lock_guard<std::mutex> lock(g_plateMutex);
        g_platedTextBlocks.erase(labelAddress);
    }

    std::vector<std::byte> fontCheck;
    if (!copy_text_font(textWidget, fontCheck)) {
        result.failure = "text_font_unavailable";
        return result;
    }

    RC::Unreal::UObject* parent = nullptr;
    textWidget->ProcessEvent(g_getParentFn, &parent);
    if (!parent || parent == textWidget) {
        result.failure = "no_parent";
        return result;
    }

    // Make the inner light-coloured plate first. The
    // label itself will be inserted INSIDE this container.
    auto* inner = create_plate_widget(g_borderClass, parent);
    if (!inner || !set_plate_brush(inner, false)) {
        result.failure = "inner_creation_failed";
        return result;
    }
    MarginParam platePadding{3.f, 1.5f, 3.f, 1.5f};
    inner->ProcessEvent(g_borderSetPaddingFn, &platePadding);

    const bool existingOuter = parent->IsA(g_borderClass);
    RC::Unreal::UObject* outer = existingOuter ? parent :
        create_plate_widget(g_borderClass, parent);
    if (!outer || !set_plate_brush(outer, true)) {
        result.failure = "outer_creation_failed";
        return result;
    }
    MarginParam darkEdge{1.f, 1.f, 1.f, 1.f};
    outer->ProcessEvent(g_borderSetPaddingFn, &darkEdge);

    // The original widget is still parented. Do not reparent it until the
    // new outer border has been placed in its former parent slot.
    if (existingOuter) {
        if (!set_content_checked(outer, g_borderSetContentFn, inner)) {
            result.failure = "existing_border_replace_failed";
            return result;
        }
        if (!set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            set_content_checked(outer, g_borderSetContentFn, textWidget);
            result.failure = "existing_border_text_attach_failed";
            return result;
        }
        result.method = "existing_border";
    } else if (g_canvasPanelClass && parent->IsA(g_canvasPanelClass)) {
        if (!g_canvasSlotClass || !g_canvasAddChildFn || !g_panelRemoveChildFn ||
            !g_canvasSlotSetLayoutFn || !g_canvasSlotSetAutoSizeFn ||
            !g_canvasSlotSetZOrderFn) {
            result.failure = "canvas_api_missing";
            return result;
        }
        std::uintptr_t oldSlot = 0;
        if (!read_at(labelAddress + g_layout.widgetSlot, oldSlot) || !oldSlot ||
            !reinterpret_cast<RC::Unreal::UObject*>(oldSlot)->IsA(g_canvasSlotClass)) {
            result.failure = "label_canvas_slot_missing";
            return result;
        }
        std::vector<std::byte> layout(g_layout.slotLayoutSize);
        std::uint8_t autoSize = 0;
        std::int32_t zOrder = 0;
        if (!safe_copy(layout.data(), reinterpret_cast<void*>(oldSlot + g_layout.slotLayout), layout.size()) ||
            !read_at(oldSlot + g_layout.slotAutoSize, autoSize) ||
            !read_at(oldSlot + g_layout.slotZOrder, zOrder)) {
            result.failure = "canvas_slot_read_failed";
            return result;
        }

        RemoveChildParams remove{textWidget, 0, {}};
        parent->ProcessEvent(g_panelRemoveChildFn, &remove);
        if (!remove.result) {
            result.failure = "canvas_remove_failed";
            return result;
        }
        CanvasAddChildParams add{outer, nullptr};
        parent->ProcessEvent(g_canvasAddChildFn, &add);
        if (!add.result) {
            // Restore the game's original label rather than leave it missing.
            CanvasAddChildParams restore{textWidget, nullptr};
            parent->ProcessEvent(g_canvasAddChildFn, &restore);
            if (restore.result) {
                restore.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
                restore.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
                restore.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
            }
            result.failure = "canvas_outer_attach_failed";
            return result;
        }
        add.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
        add.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
        add.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
        if (!set_content_checked(outer, g_borderSetContentFn, inner) ||
            !set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            RemoveChildParams removeOuter{outer, 0, {}};
            parent->ProcessEvent(g_panelRemoveChildFn, &removeOuter);
            CanvasAddChildParams restore{textWidget, nullptr};
            parent->ProcessEvent(g_canvasAddChildFn, &restore);
            if (restore.result) {
                restore.result->ProcessEvent(g_canvasSlotSetLayoutFn, layout.data());
                restore.result->ProcessEvent(g_canvasSlotSetAutoSizeFn, &autoSize);
                restore.result->ProcessEvent(g_canvasSlotSetZOrderFn, &zOrder);
            }
            result.failure = "canvas_contents_attach_failed";
            return result;
        }
        result.method = "canvas_wrapped";
    } else if (parent->IsA(g_contentWidgetClass)) {
        // Most nested labels are inside a SizeBox/Border-like single-child
        // container. Replacing its content preserves that parent's map slot.
        if (!set_content_checked(parent, g_contentSetContentFn, outer)) {
            result.failure = "content_outer_attach_failed";
            return result;
        }
        if (!set_content_checked(outer, g_borderSetContentFn, inner) ||
            !set_content_checked(inner, g_borderSetContentFn, textWidget)) {
            set_content_checked(parent, g_contentSetContentFn, textWidget);
            result.failure = "content_contents_attach_failed";
            return result;
        }
        result.method = "content_wrapped";
    } else {
        // Never wrap a generic multi-child panel (horizontal box, overlay,
        // etc.) unless its slot positioning can be preserved explicitly.
        // Failing closed keeps the original map labels readable.
        result.failure = "parent_not_safe_to_wrap";
        return result;
    }

    // Update the ORIGINAL UTextBlock. The game keeps its UObject pointer,
    // name, font metrics and text properties; only the parent is a UBorder.
    apply_plain_dark_text(textWidget);
    {
        std::lock_guard<std::mutex> lock(g_plateMutex);
        g_platedTextBlocks[labelAddress] = reinterpret_cast<std::uintptr_t>(inner);
    }
    result.success = true;
    return result;
}

// GetChildrenCount and GetChildAt are reflected UPanelWidget methods.
// Traverse ONLY children of the Resort Map's LabelCanvas. A label might be
// nested in a SizeBox/Overlay rather than itself being a UTextBlock.
struct GetPanelChildParams {
    std::int32_t index;
    std::int32_t pad;
    RC::Unreal::UObject* result;
};
static_assert(sizeof(GetPanelChildParams) == 16);

struct LabelPassStats {
    int visited = 0;
    int textBlocks = 0;
    int styled = 0;
    int bowlMatches = 0;
    int noName = 0;
    int panelWidgets = 0;
    int userWidgets = 0;
    int richTextBlocks = 0;
    int boxFailures = 0;
    int boxesNested = 0;
    int boxesDirect = 0;
    int boxesExisting = 0;
    std::vector<RC::Unreal::UObject*> pendingBoxLabels;
};

void restyle_label_widget(RC::Unreal::UObject* widget, int depth,
                          LabelPassStats& stats,
                          const std::unordered_set<std::wstring>& bowlNames,
                          bool nativeIdProven = false) {
    if (!widget || depth > 7 || stats.visited >= 700) return;
    ++stats.visited;
    if (widget->IsA(g_textBlockClass)) {
        ++stats.textBlocks;
        // Name-based mode only: match the displayed text against known bowls.
        // Unrelated label widgets must retain their native appearance.
        auto* text = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text"));
        const auto name = ftext_to_label_name(text);
        if (name.empty()) {
            ++stats.noName;
        } else if (nativeIdProven || bowlNames.find(name) != bowlNames.end()) {
            // nativeIdProven applies only to subtrees rooted at independently
            // verified game-created label widgets, never a whole map canvas.
            ++stats.bowlMatches;
            if (g_textStyle == TextStyle::Default ||
                g_textStyle == TextStyle::Inverted) {
                if (apply_outlined_map_text(reinterpret_cast<std::uintptr_t>(widget),
                                            g_textStyle == TextStyle::Inverted))
                    ++stats.styled;
            } else if (g_textStyle == TextStyle::WhitePlate) {
                // Defer canvas mutations until AFTER child enumeration.
                stats.pendingBoxLabels.push_back(widget);
            }
        }
        return;
    }
    if (g_richTextBlockClass && widget->IsA(g_richTextBlockClass))
        ++stats.richTextBlocks; // RichTextBlock widgets are not handled by TextBlock styling.

    if (g_panelWidgetClass && g_getChildrenCountFn && g_getChildAtFn &&
        widget->IsA(g_panelWidgetClass)) {
        ++stats.panelWidgets;
        std::int32_t numChildren = 0;
        widget->ProcessEvent(g_getChildrenCountFn, &numChildren);
        if (numChildren >= 0 && numChildren <= 600) {
            for (int i = 0; i < numChildren && stats.visited < 700; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                widget->ProcessEvent(g_getChildAtFn, &child);
                if (child.result && child.result != widget)
                    restyle_label_widget(child.result, depth + 1, stats, bowlNames,
                                         nativeIdProven);
            }
        }
    } else if (g_userWidgetClass && widget->IsA(g_userWidgetClass)) {
        ++stats.userWidgets;
        std::uintptr_t tree = 0;
        std::uintptr_t root = 0;
        if (g_layout.ready &&
            read_at(reinterpret_cast<std::uintptr_t>(widget) + g_layout.userWidgetTree, tree) && tree &&
            read_at(tree + g_layout.widgetTreeRoot, root) && root &&
            root != reinterpret_cast<std::uintptr_t>(widget)) {
            restyle_label_widget(reinterpret_cast<RC::Unreal::UObject*>(root),
                                 depth + 1, stats, bowlNames, nativeIdProven);
        }
    }
}

// Wrap the bowl TextBlocks collected during traversal. Replacing CanvasPanel
// children changes its indexed child list, so this runs after traversal.
void wrap_pending_box_labels(LabelPassStats& stats, bool logFailures, const char* stage) {
    for (auto* label : stats.pendingBoxLabels) {
        const auto outcome = apply_boxed_map_text(label);
        if (outcome.success) {
            ++stats.styled;
            if (outcome.method == "content_wrapped") ++stats.boxesNested;
            else if (outcome.method == "canvas_wrapped") ++stats.boxesDirect;
            else if (outcome.method == "existing_border") ++stats.boxesExisting;
        } else {
            ++stats.boxFailures;
            if (logFailures)
                write_status(std::string(stage) + " box failed: reason=" + outcome.failure);
        }
    }
}

// In name-matching mode, apply text colours before attachment. Box wrapping
// occurs after the game establishes the label's final canvas placement.
bool prime_box_text(RC::Unreal::UObject* textWidget) {
    return apply_plain_dark_text(textWidget);
}

// Native map labels pass through this attachment helper. The callback
// records identity or primes text styling before the canvas receives each label.
// The callback never suppresses or replaces UWidgets: it leaves layout,
// ownership and source-index-associated native placement with the game.
std::uintptr_t __fastcall hooked_add_map_label(std::uintptr_t panel,
                                                std::uintptr_t child) {
    if (panel && child && g_captureMapAttachments.load(std::memory_order_relaxed) &&
        panel == g_activeLabelCanvas.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        // Only read InternalIndex from the actual, live UWidget
        // supplied by the game. Cap capture in pathological rebuilds.
        std::int32_t internalIndex = -1;
        if (g_mapAttachmentByObjectIndex.size() < 2048 &&
            read_at(child + 0xC, internalIndex) &&
            internalIndex > 0 && internalIndex < 4000000) {
            auto [it, inserted] = g_mapAttachmentByObjectIndex.emplace(
                static_cast<std::uint32_t>(internalIndex), child);
            if (!inserted && it->second != child) it->second = 0; // ambiguous
        }
    }
    if (!g_idLabelStyleEnabled && panel && child && g_originalAddMapLabel &&
        panel == g_activeLabelCanvas.load(std::memory_order_relaxed) &&
        g_textBlockClass && g_setFontFn && g_setColorFn) {
        auto* widget = reinterpret_cast<RC::Unreal::UObject*>(child);
        if (widget->IsA(g_textBlockClass)) {
            auto* text = widget->GetValuePtrByPropertyNameInChain<RC::Unreal::FText>(STR("Text"));
            const auto name = ftext_to_label_name(text);
            bool isBowl = false;
            if (!name.empty()) {
                std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
                isBowl = g_bowlNames.find(name) != g_bowlNames.end();
            }
            if (isBowl) {
                const bool prepared = g_textStyle == TextStyle::WhitePlate
                    ? prime_box_text(widget)
                    : apply_outlined_map_text(child, g_textStyle == TextStyle::Inverted);
                if (prepared) {
                    const auto count = g_preparedLabelCount.fetch_add(1,
                        std::memory_order_relaxed) + 1;
                    if (count <= 8)
                        write_status("Prepared bowl label before canvas attachment: " +
                                     std::to_string(count));
                }
            }
        }
    }
    // Do not reparent or replace the game-owned label widget here.
    return g_originalAddMapLabel(panel, child);
}

// Label placement depends on native stroke point/flag arrays. Hidden-line
// mode must preserve these arrays until after label positioning.
int suppress_hidden_bowl_strokes(
    std::uintptr_t installedStrokeArray,
    const std::array<std::uint64_t, 8>& replacedIndices);

void apply_map_label_style_pass(std::uintptr_t mapWidget, const char* stage);

// Set when the game installs newly projected strokes, so that names along
// trails are moved to match (see hooked_update_map_camera).
bool g_strokesInstalled = false;

// One installed stroke in 2-D map coordinates.
struct StrokePath {
    std::int32_t index = -1;
    std::vector<Vector2D> points;
    std::vector<std::uint8_t> visible; // 0 where the line is behind terrain
};

bool read_stroke_path(std::uintptr_t record, StrokePath& path) {
    ArrayHeader points{}, flags{};
    if (!read_at(record, points) || !read_at(record + 0x10, flags) ||
        !read_at(record + 0x38, path.index) || path.index < 0 || !points.data ||
        points.num < 2 || points.num > 4096 || points.max < points.num) return false;
    path.points.resize(static_cast<std::size_t>(points.num));
    path.visible.assign(path.points.size(), 1);
    if (flags.num == points.num && flags.data)
        safe_copy(path.visible.data(), reinterpret_cast<const void*>(flags.data),
                  path.visible.size());
    return safe_copy(path.points.data(), reinterpret_cast<const void*>(points.data),
                     path.points.size() * sizeof(Vector2D)) &&
        std::all_of(path.points.begin(), path.points.end(), [](const Vector2D& p) {
            return std::isfinite(p.x) && std::isfinite(p.y) &&
                   std::abs(p.x) <= 1e9 && std::abs(p.y) <= 1e9; });
}

std::vector<StrokePath> read_stroke_paths(std::uintptr_t layer) {
    std::vector<StrokePath> result;
    ArrayHeader strokes{};
    if (!layer || !read_at(layer + 0x328, strokes) || !strokes.data || strokes.num < 0 ||
        strokes.num > 16384 || strokes.max < strokes.num) return result;
    for (int i = 0; i < strokes.num; ++i) {
        StrokePath path;
        if (read_stroke_path(strokes.data + static_cast<std::uintptr_t>(i) * 72, path))
            result.push_back(std::move(path));
    }
    return result;
}

// Bowl lines blanked by Hidden mode. Names along trails still follow them.
std::vector<StrokePath> g_hiddenBowlPaths;

// Called by the native map renderer after adding labels to LabelCanvas.
std::uintptr_t __fastcall hooked_install_map_strokes(std::uintptr_t mapWidget,
                                                      std::uintptr_t output) {
    const auto result = g_originalInstallMapStrokes(mapWidget, output);
    if (!mapWidget) return result;
    g_strokesInstalled = true;
    g_hiddenBowlPaths.clear();

    // The installer runs after label creation and transfers its native-owned
    // 72-byte stroke records to StrokeLayer (stroke array at +0x328).
    // Blanking only the installed layer's bowl stroke Num fields prevents
    // its line/circle painter from drawing bowls while preserving the
    // generator output that the label placement algorithm just consumed.
    if (g_strokeStyle == StrokeStyle::Hidden) {
        std::uintptr_t layer = 0;
        int suppressed = -1;
        if (read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer) {
            std::array<std::uint64_t, 8> indices{};
            for (std::size_t i = 0; i < indices.size(); ++i)
                indices[i] = g_bowlIndexBits[i].load(std::memory_order_acquire);
            if (g_namesAlongTrail) {
                g_hiddenBowlPaths = read_stroke_paths(layer);
                std::erase_if(g_hiddenBowlPaths, [](const StrokePath& path) {
                    return !index_is_replaced_bowl(path.index); });
            }
            suppressed = suppress_hidden_bowl_strokes(layer + 0x328, indices);
        }
        const auto call = g_hiddenStrokeCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call <= 12) {
            write_status("Hidden installed stroke layer " + std::to_string(call) +
                         ": suppressed_bowl_strokes=" + std::to_string(suppressed) +
                         ", layer_found=" + std::to_string(layer != 0));
        }
    }

    apply_map_label_style_pass(mapWidget, "stroke-install");
    return result;
}

// Name-based identification mode. ID-based styling runs after full rebuild.
// Rechecking here catches overwritten text; the box cache avoids duplication.
void apply_map_label_style_pass(std::uintptr_t mapWidget, const char* stage) {
    // In ID mode, wait for the native rebuild to finish and produce its
    // geometry-index / UObject-handle associations. Do not guess by name.
    if (g_idLabelStyleEnabled) return;
    if (!mapWidget) return;
    std::uintptr_t canvasPtr = 0;
    if (!read_at(mapWidget + kMapLabelCanvasOffset, canvasPtr) || !canvasPtr ||
        !g_panelWidgetClass || !g_getChildrenCountFn || !g_getChildAtFn ||
        !g_textBlockClass) return;

    std::unordered_set<std::wstring> bowlNames;
    {
        std::lock_guard<std::mutex> lock(g_bowlNamesMutex);
        bowlNames = g_bowlNames;
    }
    // Fail closed if no bowl names could be extracted from the current map.
    if (bowlNames.empty()) return;
    LabelPassStats stats{};
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasPtr);
    // Only style exact bowl-name matches within the map's dedicated canvas.
    if (g_textStyle == TextStyle::WhitePlate) {
        const auto prevCanvas = g_plateCanvas.exchange(canvasPtr, std::memory_order_relaxed);
        if (prevCanvas != canvasPtr) {
            std::lock_guard<std::mutex> lock(g_plateMutex);
            g_platedTextBlocks.clear();
        }
    }
    restyle_label_widget(canvas, 0, stats, bowlNames);
    wrap_pending_box_labels(stats, g_labelPasses.load(std::memory_order_relaxed) < 3, "Name-match");
    const auto pass = g_labelPasses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pass <= 8) {
        write_status("Map label pass " + std::to_string(pass) +
                     " (" + stage + "): widgets=" + std::to_string(stats.visited) +
                     ", text_blocks=" + std::to_string(stats.textBlocks) +
                     ", bowl_name_matches=" + std::to_string(stats.bowlMatches) +
                     ", styled=" + std::to_string(stats.styled) +
                     ", box_failures=" + std::to_string(stats.boxFailures) +
                     ", nested_boxes=" + std::to_string(stats.boxesNested) +
                     ", direct_boxes=" + std::to_string(stats.boxesDirect) +
                     ", existing_borders=" + std::to_string(stats.boxesExisting) +
                     ", empty_text=" + std::to_string(stats.noName) +
                     ", panels=" + std::to_string(stats.panelWidgets) +
                     ", user_widgets=" + std::to_string(stats.userWidgets) +
                     ", rich_text_blocks=" + std::to_string(stats.richTextBlocks));
    }
    return;
}

// Collect live widgets using reflected UMG child APIs and valid widget-tree
// roots. Never treat a raw native placement-record handle as a widget pointer.
void collect_canvas_widget_addresses(RC::Unreal::UObject* widget, int depth,
                  std::unordered_set<std::uintptr_t>& addresses,
                  std::unordered_map<std::uint32_t, std::uintptr_t>& objectIndexes) {
    if (!widget || depth > 10 || addresses.size() >= 2048) return;
    const auto widgetAddress = reinterpret_cast<std::uintptr_t>(widget);
    if (!addresses.insert(widgetAddress).second) return;
    // The widget has already been obtained through UMG's reflected API.
    // Never use a native placement handle as a pointer here.
    std::int32_t internalIndex = -1;
    if (read_at(widgetAddress + 0xC, internalIndex) &&
        internalIndex > 0 && internalIndex < 4000000) {
        auto [it, inserted] = objectIndexes.emplace(
            static_cast<std::uint32_t>(internalIndex), widgetAddress);
        if (!inserted && it->second != widgetAddress) it->second = 0;
    }
    if (g_panelWidgetClass && g_getChildrenCountFn && g_getChildAtFn &&
        widget->IsA(g_panelWidgetClass)) {
        std::int32_t n = 0;
        widget->ProcessEvent(g_getChildrenCountFn, &n);
        if (n >= 0 && n <= 600) {
            for (int i = 0; i < n && addresses.size() < 2048; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                widget->ProcessEvent(g_getChildAtFn, &child);
                if (child.result && child.result != widget)
                    collect_canvas_widget_addresses(child.result, depth + 1, addresses, objectIndexes);
            }
        }
    } else if (g_userWidgetClass && widget->IsA(g_userWidgetClass)) {
        std::uintptr_t tree = 0, root = 0;
        if (g_layout.ready &&
            read_at(reinterpret_cast<std::uintptr_t>(widget) + g_layout.userWidgetTree, tree) && tree &&
            read_at(tree + g_layout.widgetTreeRoot, root) && root &&
            root != reinterpret_cast<std::uintptr_t>(widget)) {
            collect_canvas_widget_addresses(reinterpret_cast<RC::Unreal::UObject*>(root),
                                            depth + 1, addresses, objectIndexes);
        }
    }
}

// Default native-ID styling pass. The only pointers on which we invoke UMG methods
// come from reflected LabelCanvas traversal and from the existing game's
// attachment callback. Native 104-byte records supply only numeric weak
// handles (InternalIndex in word0, reference serial/generation in word1).
// Do not resolve/dereference raw handles or retain object indexes across calls.
void apply_id_label_style_pass(std::uintptr_t mapWidget,
                               std::uintptr_t sourceContext) {
    if (!g_idLabelStyleEnabled || !mapWidget || !sourceContext) return;
    const auto pass = g_idLabelStylePasses.fetch_add(1,
        std::memory_order_relaxed) + 1;
    ArrayHeader geometry{}, labelSources{}, placed{};
    const bool labelSourcesOk = read_at(sourceContext + 0x80, labelSources) &&
        labelSources.num >= 0 && labelSources.num <= 1024 &&
        labelSources.max >= labelSources.num &&
        (labelSources.num == 0 || labelSources.data != 0);
    const bool geometryOk = read_at(sourceContext + 0x70, geometry) &&
        geometry.data && geometry.num > 0 && geometry.num <= kMaxSourceRecords &&
        geometry.max >= geometry.num;
    const bool placedOk = read_at(mapWidget + kMapPlacedLabelsOffset, placed) &&
        placed.data && placed.num >= 0 && placed.num <= 1024 &&
        placed.max >= placed.num;
    if (!geometryOk || !labelSourcesOk || !placedOk || !g_textBlockClass ||
        !g_getChildrenCountFn || !g_getChildAtFn || !g_panelWidgetClass) {
        if (pass <= 8) write_status("IDSTYLE skipped: missing geometry, native placement, or UMG reflection");
        return;
    }
    std::uintptr_t canvasAddress = 0;
    if (!read_at(mapWidget + kMapLabelCanvasOffset, canvasAddress) || !canvasAddress) return;
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasAddress);
    if (!canvas->IsA(g_panelWidgetClass)) return;

    // Native entries are input metadata ONLY: never interpret +0 as a pointer.
    struct Candidate { int sourceIndex; bool bowl; bool ambiguous; };
    std::unordered_map<std::uint32_t, Candidate> byIndex;
    int unreadable = 0, category1 = 0, bowlCandidates = 0, indexCollisions = 0;
    int unsupportedNativeKeys = 0;
    for (int i = 0; i < placed.num; ++i) {
        std::array<std::byte, 104> record{};
        if (!safe_copy(record.data(),
                reinterpret_cast<const void*>(placed.data +
                    static_cast<std::uintptr_t>(i) * record.size()),
                record.size())) { ++unreadable; continue; }
        std::uint64_t weakHandle = 0, key = 0;
        std::memcpy(&weakHandle, record.data(), sizeof(weakHandle));
        std::memcpy(&key, record.data() + 0x30, sizeof(key));
        const auto category = static_cast<std::uint8_t>(key);
        const int sourceIndex = static_cast<std::int32_t>(key >> 32);
        // Unknown native categories or out-of-range indexes invalidate the
        // placement-layout assumption: never style from a partial table.
        if (!((category == 1 && sourceIndex >= 0 && sourceIndex < geometry.num) ||
              (category == 2 && sourceIndex >= 0 && sourceIndex < labelSources.num))) {
            ++unsupportedNativeKeys;
            continue;
        }
        const bool isBowl = category == 1 && sourceIndex >= 0 &&
            sourceIndex < geometry.num && index_is_replaced_bowl(sourceIndex);
        if (category == 1) ++category1;
        if (isBowl) ++bowlCandidates;
        const auto objectIndex = static_cast<std::uint32_t>(weakHandle);
        const auto serial = static_cast<std::uint32_t>(weakHandle >> 32);
        if (!objectIndex || !serial) continue;
        auto [it, inserted] = byIndex.emplace(objectIndex,
            Candidate{sourceIndex, isBowl, false});
        if (!inserted) { it->second.ambiguous = true; ++indexCollisions; }
    }

    if (unreadable != 0 || unsupportedNativeKeys != 0) {
        if (pass <= 8)
            write_status("LAYOUT native label-placement check failed: unreadable=" +
                std::to_string(unreadable) + ", unsupported_keys=" +
                std::to_string(unsupportedNativeKeys) +
                "; leaving native labels untouched.");
        return;
    }

    // Only style widgets independently identified by reflected UMG traversal
    // and the native attachment callback. Do not interpret packed UObject
    // registry entries as direct widget pointers.
    std::unordered_set<std::uintptr_t> canvasAddresses;
    std::unordered_map<std::uint32_t, std::uintptr_t> liveByIndex;
    collect_canvas_widget_addresses(canvas, 0, canvasAddresses, liveByIndex);
    std::unordered_map<std::uint32_t, std::uintptr_t> attachedByIndex;
    {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        attachedByIndex = g_mapAttachmentByObjectIndex;
    }
    std::unordered_set<std::uintptr_t> roots;
    int skippedAmbiguous = 0, absentTree = 0, absentAttachment = 0, mismatch = 0;
    for (const auto& [index, candidate] : byIndex) {
        if (!candidate.bowl) continue;
        if (candidate.ambiguous) { ++skippedAmbiguous; continue; }
        const auto foundTree = liveByIndex.find(index);
        if (foundTree == liveByIndex.end() || !foundTree->second) {
            ++absentTree; continue;
        }
        const auto foundAttachment = attachedByIndex.find(index);
        if (foundAttachment == attachedByIndex.end() || !foundAttachment->second) {
            ++absentAttachment; continue;
        }
        if (foundTree->second != foundAttachment->second ||
            foundTree->second == canvasAddress ||
            !canvasAddresses.count(foundTree->second)) {
            ++mismatch; continue;
        }
        // The two independently obtained live pointers agree.
        // Native weak handles are never dereferenced, and object indexes
        // are not retained after this rebuild.
        roots.insert(foundTree->second);
    }

    // Label roots may be TextBlocks or containers such as SizeBoxes. Style
    // their contained TextBlocks, never unrelated LabelCanvas descendants.
    LabelPassStats stats{};
    const std::unordered_set<std::wstring> unusedNames;
    if (g_textStyle == TextStyle::WhitePlate) {
        const auto previousCanvas = g_plateCanvas.exchange(canvasAddress,
            std::memory_order_relaxed);
        if (previousCanvas != canvasAddress) {
            std::lock_guard<std::mutex> lock(g_plateMutex);
            g_platedTextBlocks.clear();
        }
    }
    for (const auto root : roots) {
        auto* widget = reinterpret_cast<RC::Unreal::UObject*>(root);
        restyle_label_widget(widget, 0, stats, unusedNames, true);
    }
    wrap_pending_box_labels(stats, pass <= 3, "IDSTYLE");
    if (pass <= 8) {
        write_status("IDSTYLE pass=" + std::to_string(pass) +
            " placed=" + std::to_string(placed.num) +
            " category1=" + std::to_string(category1) +
            " bowl_candidates=" + std::to_string(bowlCandidates) +
            " eligible_roots=" + std::to_string(roots.size()) +
            " matched_textblocks=" + std::to_string(stats.bowlMatches) +
            " styled=" + std::to_string(stats.styled) +
            " boxes_nested=" + std::to_string(stats.boxesNested) +
            " boxes_direct=" + std::to_string(stats.boxesDirect) +
            " boxes_existing=" + std::to_string(stats.boxesExisting) +
            " box_failures=" + std::to_string(stats.boxFailures) +
            " skipped_ambiguous=" + std::to_string(skippedAmbiguous) +
            " absent_tree=" + std::to_string(absentTree) +
            " absent_attachment=" + std::to_string(absentAttachment) +
            " mismatched_addresses=" + std::to_string(mismatch) +
            " duplicated_native_indexes=" + std::to_string(indexCollisions) +
            " unreadable=" + std::to_string(unreadable));
    }
}

// --- Trail names along the line -------------------------------------------
// With trail_name_position = along trail, each trail's own label is rotated
// and moved onto a straight part of its line, the line is cut around it (see
// NameGap) and the difficulty dot beside the name is hidden, unless the line
// itself is hidden and the dot is all that shows the difficulty. Trails without
// room for their name keep the game's label. Everything here runs on the game
// thread, after the game has created or repositioned its labels.
struct ViewportSizeParams { RC::Unreal::UObject* context; Vector2D result; };
struct ViewportScaleParams { RC::Unreal::UObject* context; float result; };

struct AlongLabelApi {
    bool ready = false;
    RC::Unreal::UFunction* setAngle = nullptr;
    RC::Unreal::UFunction* setPivot = nullptr;
    RC::Unreal::UFunction* setVisibility = nullptr;
    RC::Unreal::UFunction* getVisibility = nullptr;
    RC::Unreal::UFunction* prepass = nullptr;
    RC::Unreal::UFunction* getDesiredSize = nullptr;
    RC::Unreal::UFunction* setPosition = nullptr;
    RC::Unreal::UFunction* getViewportSize = nullptr;
    RC::Unreal::UFunction* getViewportScale = nullptr;
    RC::Unreal::UObject* layoutLibrary = nullptr;
    std::size_t visibilityOffset = 0; // UWidget::Visibility
    RC::Unreal::UFunction* setTranslation = nullptr;
    // Optional: used to keep names off the map's legend panel.
    RC::Unreal::UFunction* getGeometry = nullptr;
    RC::Unreal::UFunction* getLocalSize = nullptr;
    RC::Unreal::UFunction* localToAbsolute = nullptr;
    RC::Unreal::UFunction* absoluteToLocal = nullptr;
    RC::Unreal::UObject* slateLibrary = nullptr;
    std::size_t geometryBytes = 0;    // FGeometry; 0 = legend avoidance is off
    std::size_t legendOffset = 0;     // UResortMapViewWidget::LegendPanel
} g_along;

// ESlateVisibility values.
constexpr std::uint8_t kCollapsed = 1, kHidden = 2, kHitTestInvisible = 3;

struct AlongLabel {
    std::uint64_t handle = 0; // weak handle in the game's placement record
    std::int32_t sourceIndex = -1;
    RC::Unreal::UObject* root = nullptr;
    RC::Unreal::UObject* slot = nullptr;
    Vector2D size{};          // area needed on the trail
    Vector2D rootSize{};      // the whole widget
    Vector2D anchor{};        // point of the widget that goes on the line
    double anchorShift = 0.0; // distance of that point from the middle of `size`
    Vector2D dotShift{};      // moves a kept dot to the left of the name
    bool keepDot = false;     // hidden bowl: the dot shows its difficulty
    std::vector<std::pair<RC::Unreal::UObject*, std::uint8_t>> dots; // original visibility
    bool dotsHidden = false;
    bool rotated = false;
};
std::vector<AlongLabel> g_alongLabels;
std::uintptr_t g_alongMapWidget = 0;
// Last position of each name as a fraction of its trail, so names do not jump
// between equally good places while the camera moves.
std::unordered_map<std::int32_t, double> g_alongFractions;
std::atomic<unsigned int> g_alongPasses{0};

struct LabelBox { double left, top, right, bottom; };
struct LabelDisc { double x, y, radius; };

// 104-byte native placement record: weak handle +0x00, box +0x08, key +0x30.
struct PlacedLabel { std::uint64_t handle; LabelBox box; int category; std::int32_t index; };

bool read_placed_labels(std::uintptr_t mapWidget, std::vector<PlacedLabel>& result) {
    ArrayHeader placed{};
    if (!read_at(mapWidget + kMapPlacedLabelsOffset, placed) || placed.num < 0 ||
        placed.num > 1024 || placed.max < placed.num || (placed.num > 0 && !placed.data))
        return false;
    for (int i = 0; i < placed.num; ++i) {
        std::array<std::byte, 104> record{};
        if (!read_at(placed.data + static_cast<std::uintptr_t>(i) * record.size(), record))
            return false;
        PlacedLabel label{};
        std::uint64_t key = 0;
        std::memcpy(&label.handle, record.data(), sizeof(label.handle));
        std::memcpy(&label.box, record.data() + 0x08, sizeof(label.box));
        std::memcpy(&key, record.data() + 0x30, sizeof(key));
        label.category = static_cast<std::uint8_t>(key);
        label.index = static_cast<std::int32_t>(key >> 32);
        result.push_back(label);
    }
    return true;
}

void set_widget_visibility(RC::Unreal::UObject* widget, std::uint8_t visibility) {
    widget->ProcessEvent(g_along.setVisibility, &visibility);
}

void set_dots_hidden(AlongLabel& label, bool hidden) {
    if (label.dotsHidden == hidden) return;
    for (const auto& [dot, original] : label.dots)
        set_widget_visibility(dot, hidden ? kCollapsed : original);
    label.dotsHidden = hidden;
}

bool contains_text(RC::Unreal::UObject* widget, int depth = 0) {
    if (!widget || depth > 6) return false;
    if (widget->IsA(g_textBlockClass)) return true;
    if (!widget->IsA(g_panelWidgetClass)) return false;
    std::int32_t count = 0;
    widget->ProcessEvent(g_getChildrenCountFn, &count);
    for (int i = 0; i < count && i < 16; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        widget->ProcessEvent(g_getChildAtFn, &child);
        if (contains_text(child.result, depth + 1)) return true;
    }
    return false;
}

// Visible area in label-canvas units; empty if it cannot be determined.
std::optional<LabelBox> map_viewport(std::uintptr_t mapWidget) {
    auto* widget = reinterpret_cast<RC::Unreal::UObject*>(mapWidget);
    ViewportSizeParams size{widget, {}};
    ViewportScaleParams scale{widget, 0.f};
    g_along.layoutLibrary->ProcessEvent(g_along.getViewportSize, &size);
    g_along.layoutLibrary->ProcessEvent(g_along.getViewportScale, &scale);
    if (!(scale.result > 0.01f) || !(size.result.x > 1.0) || !(size.result.y > 1.0))
        return std::nullopt;
    return LabelBox{0.0, 0.0, size.result.x / scale.result, size.result.y / scale.result};
}

// The legend panel's area in label-canvas units, if it is showing.
std::optional<LabelBox> legend_area(std::uintptr_t mapWidget, RC::Unreal::UObject* canvas) {
    const std::size_t bytes = g_along.geometryBytes;
    RC::Unreal::UObject* legend = nullptr;
    std::uint8_t visibility = kCollapsed;
    if (!bytes || !canvas || !read_at(mapWidget + g_along.legendOffset, legend) || !legend ||
        !read_at(reinterpret_cast<std::uintptr_t>(legend) + g_along.visibilityOffset, visibility) ||
        visibility == kCollapsed || visibility == kHidden) return std::nullopt;
    // Parameters: FGeometry, then a point (if any), then the returned point.
    using Buffer = std::array<std::byte, 0x100>;
    alignas(16) Buffer legendGeometry{}, canvasGeometry{};
    legend->ProcessEvent(g_along.getGeometry, legendGeometry.data());
    canvas->ProcessEvent(g_along.getGeometry, canvasGeometry.data());
    const auto call = [&](RC::Unreal::UFunction* fn, const Buffer& geometry, const Vector2D* point) {
        alignas(16) Buffer params{};
        std::memcpy(params.data(), geometry.data(), bytes);
        if (point) std::memcpy(params.data() + bytes, point, sizeof(*point));
        g_along.slateLibrary->ProcessEvent(fn, params.data());
        Vector2D result{};
        std::memcpy(&result, params.data() + bytes + (point ? sizeof(Vector2D) : 0), sizeof(result));
        return result;
    };
    const auto to_canvas = [&](const Vector2D& local) {
        const Vector2D absolute = call(g_along.localToAbsolute, legendGeometry, &local);
        return call(g_along.absoluteToLocal, canvasGeometry, &absolute);
    };
    const Vector2D size = call(g_along.getLocalSize, legendGeometry, nullptr);
    const Vector2D canvasSize = call(g_along.getLocalSize, canvasGeometry, nullptr);
    // Not laid out yet: there is no position to avoid until the next update.
    if (!(size.x > 1.0 && size.y > 1.0 && canvasSize.x > 1.0 && canvasSize.y > 1.0))
        return std::nullopt;
    const Vector2D a = to_canvas({0.0, 0.0}), b = to_canvas(size);
    if (!(b.x > a.x && b.y > a.y)) return std::nullopt; // also rejects NaN
    return LabelBox{a.x, a.y, b.x, b.y};
}

// Cover a rotated name with overlapping discs, for overlap tests.
std::vector<LabelDisc> name_discs(const NameGap& gap, const Vector2D& size) {
    const double radius = size.y * 0.45;
    const double reach = std::max(0.0, size.x / 2 - radius);
    const int steps = std::max(1, static_cast<int>(std::ceil(reach * 2 / (radius * 1.5))));
    std::vector<LabelDisc> result;
    for (int i = 0; i <= steps; ++i) {
        const double along = -reach + reach * 2 * i / steps;
        result.push_back({gap.cx + gap.ux * along, gap.cy + gap.uy * along, radius});
    }
    return result;
}

// Map lines sampled at regular steps, so that a name can avoid junctions and
// other lines running through it.
class LineMap {
public:
    LineMap(const std::vector<StrokePath>& strokes, const std::optional<LabelBox>& area) {
        for (const auto& stroke : strokes) {
            double along = 0.0;
            for (std::size_t i = 1; i < stroke.points.size(); ++i) {
                const Vector2D a = stroke.points[i - 1], b = stroke.points[i];
                const double length = std::hypot(b.x - a.x, b.y - a.y);
                const double start = along;
                along += length;
                if (!stroke.visible[i - 1] && !stroke.visible[i]) continue;
                if (area && (std::max(a.x, b.x) < area->left || std::min(a.x, b.x) > area->right ||
                             std::max(a.y, b.y) < area->top || std::min(a.y, b.y) > area->bottom))
                    continue;
                const int steps = std::clamp(static_cast<int>(std::ceil(length / kStep)), 1, 2000);
                for (int k = 0; k < steps; ++k) {
                    const double t = (k + 0.5) / steps;
                    const Sample sample{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                                        start + length * t, &stroke};
                    m_cells[key(cell(sample.x), cell(sample.y))].push_back(sample);
                }
            }
        }
    }

    // Length of line inside a name's area, leaving out the part of its own
    // trail that the name replaces (from `from` to `to` along that trail).
    double inside(const NameGap& gap, const StrokePath& own, double from, double to) const {
        const double ex = gap.halfLength * std::abs(gap.ux) + gap.halfHeight * std::abs(gap.uy);
        const double ey = gap.halfLength * std::abs(gap.uy) + gap.halfHeight * std::abs(gap.ux);
        int count = 0;
        for (int cy = cell(gap.cy - ey); cy <= cell(gap.cy + ey); ++cy) {
            for (int cx = cell(gap.cx - ex); cx <= cell(gap.cx + ex); ++cx) {
                const auto found = m_cells.find(key(cx, cy));
                if (found == m_cells.end()) continue;
                for (const auto& sample : found->second) {
                    if (sample.stroke == &own && sample.along >= from && sample.along <= to) continue;
                    if (inside_gap(gap, sample.x, sample.y, 0.0)) ++count;
                }
            }
        }
        return count * kStep;
    }

private:
    static constexpr double kStep = 4.0, kCell = 32.0;
    struct Sample { double x, y, along; const StrokePath* stroke; };
    static int cell(double v) {
        return static_cast<int>(std::floor(std::clamp(v, -1e6, 1e6) / kCell));
    }
    static std::uint64_t key(int x, int y) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
               static_cast<std::uint32_t>(y);
    }
    std::unordered_map<std::uint64_t, std::vector<Sample>> m_cells;
};

enum class AlongResult { Placed, TooShort, NoRoom, Crowded };

// What a name has to keep clear of. `lines` supplies the LineMap on demand:
// it is only needed when a new position has to be found.
struct AlongSurroundings {
    std::optional<LabelBox> viewport;
    std::vector<LabelBox> boxes;   // labels that keep the game's position
    std::vector<LabelDisc> discs;  // names already placed along a trail
    std::function<const LineMap&()> lines;
};

// Find the best straight stretch of a trail for a name of the given size.
// With keepPrevious (camera moving) a previous position is kept while it still
// fits; otherwise it only gives way to a clearly better one.
AlongResult choose_along_position(const StrokePath& stroke, const Vector2D& size,
                                  double previousFraction, bool keepPrevious,
                                  const AlongSurroundings& around,
                                  NameGap& gap, double& fraction) {
    constexpr double kEndMargin = 5.0;       // line-free space at each end of the name
    constexpr double kMaximumBend = 0.8;     // of the name's height
    constexpr double kGoodLineEnd = 40.0;    // line that should remain beyond the name
    constexpr double kPreviousAdvantage = 0.25;
    const auto& path = stroke.points;
    std::vector<double> distance(path.size(), 0.0);
    for (std::size_t i = 1; i < path.size(); ++i)
        distance[i] = distance[i - 1] + std::hypot(path[i].x - path[i - 1].x,
                                                   path[i].y - path[i - 1].y);
    const double length = distance.back();
    const double half = size.x / 2 + kEndMargin;
    // Leave some line showing at both ends of the name.
    if (!std::isfinite(length) || length < half * 2 * 1.2) return AlongResult::TooShort;

    // Aim for the middle of the part of the trail that can be seen.
    double middle = length / 2, shown = length;
    {
        double first = -1.0, last = -1.0;
        for (std::size_t i = 0; i < path.size(); ++i) {
            const auto& p = path[i];
            if (!stroke.visible[i] || (around.viewport &&
                (p.x < around.viewport->left || p.x > around.viewport->right ||
                 p.y < around.viewport->top || p.y > around.viewport->bottom))) continue;
            if (first < 0.0) first = distance[i];
            last = distance[i];
        }
        if (last - first > half * 2) {
            middle = (first + last) / 2;
            shown = last - first;
        }
    }

    const auto point_at = [&](double s) -> Vector2D {
        const auto upper = std::upper_bound(distance.begin(), distance.end(), s);
        const std::size_t i = std::clamp<std::size_t>(
            static_cast<std::size_t>(upper - distance.begin()), 1, path.size() - 1);
        const double step = distance[i] - distance[i - 1];
        const double t = step > 1e-9 ? std::clamp((s - distance[i - 1]) / step, 0.0, 1.0) : 0.0;
        return {path[i - 1].x + (path[i].x - path[i - 1].x) * t,
                path[i - 1].y + (path[i].y - path[i - 1].y) * t};
    };
    struct Candidate { double s, score; NameGap gap; };
    // Where a name centred at distance s would go, if the trail is straight
    // enough there. The score (lower is better) leaves out other map lines.
    const auto evaluate = [&](double s) -> std::optional<Candidate> {
        const Vector2D a = point_at(s - half), b = point_at(s + half);
        const double chord = std::hypot(b.x - a.x, b.y - a.y);
        if (chord < half * 2 * 0.9) return std::nullopt;
        double ux = (b.x - a.x) / chord, uy = (b.y - a.y) / chord;
        double low = 0.0, high = 0.0;
        int inside = 0, covered = 0;
        for (std::size_t i = static_cast<std::size_t>(
                 std::lower_bound(distance.begin(), distance.end(), s - half) - distance.begin());
             i < path.size() && distance[i] <= s + half; ++i) {
            const double off = (path[i].y - a.y) * ux - (path[i].x - a.x) * uy;
            low = std::min(low, off);
            high = std::max(high, off);
            ++inside;
            if (!stroke.visible[i]) ++covered;
        }
        const double bend = high - low;
        if (bend > size.y * kMaximumBend) return std::nullopt;
        const double shift = (low + high) / 2;
        const double cx = (a.x + b.x) / 2 - uy * shift, cy = (a.y + b.y) / 2 + ux * shift;
        // Never upside down.
        if (ux < 0.0) { ux = -ux; uy = -uy; }
        if (around.viewport) {
            const double ex = half * ux + size.y / 2 * std::abs(uy);
            const double ey = half * std::abs(uy) + size.y / 2 * ux;
            if (cx - ex < around.viewport->left || cx + ex > around.viewport->right ||
                cy - ey < around.viewport->top || cy + ey > around.viewport->bottom)
                return std::nullopt;
        }
        const double lineEnd = std::min(s - half, length - s - half);
        const double score = bend / size.y                       // straight
            + 0.8 * std::abs(s - middle) / shown                 // central
            + 0.6 * std::max(0.0, 1.0 - lineEnd / kGoodLineEnd)  // line on both sides
            + 0.15 * std::abs(uy)                                // easy to read
            + (inside ? static_cast<double>(covered) / inside : 0.0);
        return Candidate{s, score, {cx, cy, ux, uy, half, size.y / 2}};
    };
    const auto blocked = [&](const NameGap& g) {
        for (const auto& own : name_discs(g, size)) {
            for (const auto& box : around.boxes) {
                const double dx = std::max({box.left - own.x, 0.0, own.x - box.right});
                const double dy = std::max({box.top - own.y, 0.0, own.y - box.bottom});
                if (dx * dx + dy * dy < own.radius * own.radius) return true;
            }
            for (const auto& disc : around.discs) {
                const double r = disc.radius + own.radius;
                const double dx = disc.x - own.x, dy = disc.y - own.y;
                if (dx * dx + dy * dy < r * r) return true;
            }
        }
        return false;
    };
    const auto take = [&](const Candidate& c) {
        gap = c.gap;
        fraction = c.s / length;
        return AlongResult::Placed;
    };
    std::optional<Candidate> previous;
    if (previousFraction >= 0.0) {
        previous = evaluate(std::clamp(previousFraction * length, half, length - half));
        if (previous && blocked(previous->gap)) previous.reset();
        if (previous && keepPrevious) return take(*previous);
    }
    std::vector<Candidate> candidates;
    const int samples = std::clamp(static_cast<int>(length / 8.0), 8, 80);
    for (int i = 0; i <= samples; ++i) {
        if (const auto c = evaluate(half + (length - half * 2) * i / samples))
            candidates.push_back(*c);
    }
    if (candidates.empty() && !previous) return AlongResult::NoRoom;
    // A line crossing the name at right angles costs about 0.4.
    const LineMap& lines = around.lines();
    const auto add_lines = [&](Candidate& c) {
        c.score += std::min(1.5, 0.4 * lines.inside(c.gap, stroke, c.s - half - size.y,
                                                    c.s + half + size.y) / size.y);
    };
    for (auto& c : candidates) add_lines(c);
    if (previous) add_lines(*previous);
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    for (const auto& c : candidates) {
        if (previous && previous->score <= c.score + kPreviousAdvantage) return take(*previous);
        if (!blocked(c.gap)) return take(c);
    }
    return previous ? take(*previous) : AlongResult::Crowded;
}

// Move every trail name onto its freshly projected line. Runs after a full map
// rebuild (settled) and after each camera movement; in both cases the game has
// just put its labels at their normal positions.
void update_along_labels(std::uintptr_t mapWidget, bool settled, bool logResult) {
    g_nameGaps.clear();
    if (g_alongLabels.empty() || mapWidget != g_alongMapWidget) return;
    std::vector<PlacedLabel> placed;
    std::uintptr_t layer = 0;
    if (!read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapStrokeLayerOffset, layer) || !layer) return;

    // Only touch widgets the game still lists: the label canvas owns those.
    std::unordered_map<std::uint64_t, const PlacedLabel*> current;
    for (const auto& label : placed) current[label.handle] = &label;
    std::erase_if(g_alongLabels, [&](const AlongLabel& label) {
        return !current.count(label.handle); });

    std::vector<LabelBox> fixedBoxes; // labels that keep the game's position
    std::unordered_set<std::uint64_t> movable;
    for (const auto& label : g_alongLabels) movable.insert(label.handle);
    for (const auto& label : placed)
        if (!movable.count(label.handle)) fixedBoxes.push_back(label.box);
    RC::Unreal::UObject* canvas = nullptr;
    read_at(mapWidget + kMapLabelCanvasOffset, canvas);
    const auto legend = legend_area(mapWidget, canvas);
    if (legend) fixedBoxes.push_back(*legend);

    // A trail split into several strokes uses the one with the most points.
    const auto strokes = read_stroke_paths(layer);
    std::unordered_map<std::int32_t, const StrokePath*> strokeByIndex;
    for (const auto* source : {&strokes, &std::as_const(g_hiddenBowlPaths)}) {
        for (const auto& stroke : *source) {
            auto& best = strokeByIndex[stroke.index];
            if (!best || stroke.points.size() > best->points.size()) best = &stroke;
        }
    }
    const auto stroke_of = [&](const AlongLabel& label) -> const StrokePath* {
        const auto found = strokeByIndex.find(label.sourceIndex);
        return found == strokeByIndex.end() ? nullptr : found->second;
    };
    if (settled) {
        // Names with the least room to move choose first.
        std::unordered_map<std::uint64_t, double> slack;
        for (const auto& label : g_alongLabels) {
            double length = 0.0;
            if (const auto* stroke = stroke_of(label))
                for (std::size_t i = 1; i < stroke->points.size(); ++i)
                    length += std::hypot(stroke->points[i].x - stroke->points[i - 1].x,
                                         stroke->points[i].y - stroke->points[i - 1].y);
            slack[label.handle] = length / label.size.x;
        }
        std::stable_sort(g_alongLabels.begin(), g_alongLabels.end(),
            [&](const AlongLabel& a, const AlongLabel& b) {
                return slack[a.handle] < slack[b.handle]; });
    }

    AlongSurroundings around;
    around.viewport = map_viewport(mapWidget);
    std::optional<LineMap> lineMap;
    around.lines = [&]() -> const LineMap& {
        if (!lineMap) lineMap.emplace(strokes, around.viewport);
        return *lineMap;
    };
    struct Choice { bool rejected = false; AlongResult result{}; NameGap gap{}; double fraction = -1.0; };
    std::vector<Choice> choices(g_alongLabels.size());
    int counts[4]{}, missing = 0;
    // A name that does not fit goes back to the game's position, where it can
    // cover a name placed earlier. Choose again around it when that happens.
    const int passes = settled ? 4 : 1;
    for (int pass = 0; pass < passes; ++pass) {
        around.boxes = fixedBoxes;
        around.discs.clear();
        for (std::size_t i = 0; i < choices.size(); ++i)
            if (choices[i].rejected) around.boxes.push_back(current[g_alongLabels[i].handle]->box);
        bool again = false;
        for (std::size_t i = 0; i < choices.size(); ++i) {
            auto& choice = choices[i];
            if (choice.rejected) continue;
            const auto& label = g_alongLabels[i];
            const auto* stroke = stroke_of(label);
            if (!stroke) {
                ++missing;
            } else {
                const auto previous = g_alongFractions.find(label.sourceIndex);
                choice.result = choose_along_position(*stroke, label.size,
                    previous == g_alongFractions.end() ? -1.0 : previous->second,
                    !settled, around, choice.gap, choice.fraction);
                if (choice.result == AlongResult::Placed) {
                    for (const auto& disc : name_discs(choice.gap, label.size))
                        around.discs.push_back(disc);
                    continue;
                }
                ++counts[static_cast<int>(choice.result)];
            }
            choice.rejected = true;
            around.boxes.push_back(current[label.handle]->box);
            again = true;
        }
        if (!again) break;
    }

    for (std::size_t i = 0; i < choices.size(); ++i) {
        auto& label = g_alongLabels[i];
        const auto& choice = choices[i];
        if (choice.rejected) {
            // The game has already placed this label; undo only our changes.
            set_dots_hidden(label, false);
            if (label.rotated) {
                float angle = 0.f;
                label.root->ProcessEvent(g_along.setAngle, &angle);
                if (label.keepDot) {
                    Vector2D none{};
                    label.dots.front().first->ProcessEvent(g_along.setTranslation, &none);
                }
                label.rotated = false;
            }
            continue;
        }
        ++counts[static_cast<int>(AlongResult::Placed)];
        const NameGap& gap = choice.gap;
        set_dots_hidden(label, !label.keepDot);
        if (!label.rotated) {
            Vector2D pivot{label.anchor.x / label.rootSize.x, label.anchor.y / label.rootSize.y};
            label.root->ProcessEvent(g_along.setPivot, &pivot);
            if (label.keepDot)
                label.dots.front().first->ProcessEvent(g_along.setTranslation, &label.dotShift);
            label.rotated = true;
        }
        float angle = static_cast<float>(std::atan2(gap.uy, gap.ux) * 180.0 / 3.14159265358979323846);
        label.root->ProcessEvent(g_along.setAngle, &angle);
        Vector2D position{
            gap.cx + gap.ux * label.anchorShift - label.anchor.x,
            gap.cy + gap.uy * label.anchorShift - label.anchor.y};
        label.slot->ProcessEvent(g_along.setPosition, &position);
        // The game hides labels whose own anchor has left the screen.
        set_widget_visibility(label.root, kHitTestInvisible);
        g_alongFractions[label.sourceIndex] = choice.fraction;
        g_nameGaps[label.sourceIndex] = gap;
    }
    if (logResult) {
        write_status("ALONG labels=" + std::to_string(g_alongLabels.size()) +
            " placed=" + std::to_string(counts[0]) + " too_short=" + std::to_string(counts[1]) +
            " no_room=" + std::to_string(counts[2]) + " crowded=" + std::to_string(counts[3]) +
            " no_stroke=" + std::to_string(missing) +
            " hidden_bowl_lines=" + std::to_string(g_hiddenBowlPaths.size()) +
            " other_labels=" + std::to_string(fixedBoxes.size() - (legend ? 1 : 0)) +
            (legend ? " legend=" + std::to_string(static_cast<int>(legend->left)) + "," +
                      std::to_string(static_cast<int>(legend->top)) + "-" +
                      std::to_string(static_cast<int>(legend->right)) + "," +
                      std::to_string(static_cast<int>(legend->bottom))
                    : std::string(" legend=none")) +
            (around.viewport
                ? " viewport=" + std::to_string(static_cast<int>(around.viewport->right)) + "x" +
                  std::to_string(static_cast<int>(around.viewport->bottom))
                : std::string(" viewport=unknown")));
    }
}

// Collect the trail labels of a newly rebuilt map and place them.
void rebuild_along_labels(std::uintptr_t mapWidget, std::uintptr_t sourceContext) {
    g_alongLabels.clear();
    g_nameGaps.clear();
    g_strokesInstalled = false;
    if (!g_along.ready || !g_namesAlongTrail || !mapWidget || !sourceContext) return;
    if (mapWidget != g_alongMapWidget) g_alongFractions.clear();
    g_alongMapWidget = mapWidget;

    ArrayHeader geometry{};
    std::vector<PlacedLabel> placed;
    std::uintptr_t canvasAddress = 0;
    if (!read_at(sourceContext + 0x70, geometry) || !geometry.data || geometry.num < 1 ||
        geometry.num > kMaxSourceRecords || geometry.max < geometry.num ||
        !read_placed_labels(mapWidget, placed) ||
        !read_at(mapWidget + kMapLabelCanvasOffset, canvasAddress) || !canvasAddress) return;
    auto* canvas = reinterpret_cast<RC::Unreal::UObject*>(canvasAddress);
    if (!canvas->IsA(g_panelWidgetClass)) return;
    g_nameGapsShown = true;

    // Placement records hold weak handles. Match their object index to the
    // label canvas's own children instead of resolving the handle.
    std::unordered_map<std::uint32_t, RC::Unreal::UObject*> childByIndex;
    std::int32_t count = 0;
    canvas->ProcessEvent(g_getChildrenCountFn, &count);
    for (int i = 0; i < count && i < 2048; ++i) {
        GetPanelChildParams child{i, 0, nullptr};
        canvas->ProcessEvent(g_getChildAtFn, &child);
        std::int32_t objectIndex = -1;
        if (child.result &&
            read_at(reinterpret_cast<std::uintptr_t>(child.result) + 0xC, objectIndex))
            childByIndex[static_cast<std::uint32_t>(objectIndex)] = child.result;
    }
    for (const auto& item : placed) {
        std::uint8_t shape = 0xFF; // 0 = trail or bowl, 1 = lift
        if (item.category != 1 || item.index < 0 || item.index >= geometry.num ||
            !read_at(geometry.data + static_cast<std::uintptr_t>(item.index) * kSourceRecordBytes,
                     shape) || shape != 0) continue;
        const auto found = childByIndex.find(static_cast<std::uint32_t>(item.handle));
        if (found == childByIndex.end()) continue;
        AlongLabel label;
        label.handle = item.handle;
        label.sourceIndex = item.index;
        label.root = found->second;
        if (!contains_text(label.root) ||
            !read_at(reinterpret_cast<std::uintptr_t>(label.root) + g_layout.widgetSlot, label.slot) ||
            !label.slot || !label.slot->IsA(g_canvasSlotClass)) continue;
        if (label.root->IsA(g_panelWidgetClass)) {
            std::int32_t parts = 0;
            label.root->ProcessEvent(g_getChildrenCountFn, &parts);
            for (int i = 0; i < parts && i < 8; ++i) {
                GetPanelChildParams child{i, 0, nullptr};
                label.root->ProcessEvent(g_getChildAtFn, &child);
                if (!child.result || contains_text(child.result)) continue;
                std::uint8_t visibility = 0;
                child.result->ProcessEvent(g_along.getVisibility, &visibility);
                label.dots.emplace_back(child.result, visibility);
            }
        }
        // Measure the same way the game measures its labels: first with the
        // dot (if it stays), then the name alone.
        Vector2D dotSize{};
        if (g_strokeStyle == StrokeStyle::Hidden && index_is_replaced_bowl(item.index) &&
            label.dots.size() == 1) {
            label.root->ProcessEvent(g_along.prepass, nullptr);
            label.root->ProcessEvent(g_along.getDesiredSize, &label.rootSize);
            label.dots.front().first->ProcessEvent(g_along.getDesiredSize, &dotSize);
            label.keepDot = dotSize.x > 1.0 && dotSize.x < 100.0 &&
                            dotSize.y > 1.0 && dotSize.y < 100.0;
        }
        set_dots_hidden(label, true);
        label.root->ProcessEvent(g_along.prepass, nullptr);
        label.root->ProcessEvent(g_along.getDesiredSize, &label.size);
        if (!(label.size.x > 1.0 && label.size.x < 4000.0 &&
              label.size.y > 1.0 && label.size.y < 400.0)) {
            set_dots_hidden(label, false);
            continue;
        }
        if (label.keepDot && label.rootSize.y > label.size.y + dotSize.y / 2) {
            // The game stacks a bowl's dot above its name. Put it to the left
            // instead, so that both follow the trail: the name's own centre
            // goes on the line and the dot is drawn beside it.
            constexpr double kDotSpacing = 4.0; // as for the game's trail labels
            const Vector2D name = label.size;
            label.size.x = dotSize.x + kDotSpacing + name.x;
            label.size.y = std::max(name.y, dotSize.y);
            label.anchor = {label.rootSize.x / 2, label.rootSize.y - name.y / 2};
            label.anchorShift = (dotSize.x + kDotSpacing) / 2;
            label.dotShift = {-(name.x / 2 + kDotSpacing + dotSize.x / 2),
                              label.anchor.y - dotSize.y / 2};
        } else {
            if (label.keepDot) label.size = label.rootSize; // already side by side
            else label.rootSize = label.size;
            label.anchor = {label.rootSize.x / 2, label.rootSize.y / 2};
        }
        g_alongLabels.push_back(std::move(label));
    }
    update_along_labels(mapWidget, true, g_alongPasses.fetch_add(1) < 60);
}

// Called by the game every frame while the map is open. When the camera has
// moved it installs newly projected strokes and repositions its own labels.
using UpdateMapCameraFn = void(__fastcall*)(std::uintptr_t mapWidget, float deltaSeconds);
UpdateMapCameraFn g_originalUpdateMapCamera = nullptr;
void* g_updateMapCameraAddress = nullptr;

void __fastcall hooked_update_map_camera(std::uintptr_t mapWidget, float deltaSeconds) {
    g_strokesInstalled = false;
    g_originalUpdateMapCamera(mapWidget, deltaSeconds);
    if (g_alongLabels.empty() || mapWidget != g_alongMapWidget) return;
    std::uintptr_t canvas = 0;
    std::uint8_t visibility = kCollapsed;
    g_nameGapsShown = read_at(mapWidget + kMapLabelCanvasOffset, canvas) && canvas &&
        read_at(canvas + g_along.visibilityOffset, visibility) &&
        visibility != kCollapsed && visibility != kHidden;
    if (g_strokesInstalled) update_along_labels(mapWidget, false, false);
    g_strokesInstalled = false;
}

// Run the final label styling pass after native rebuild has completed.
// The native function returns double and takes three pointer-sized arguments.
double __fastcall hooked_full_map_rebuild(std::uintptr_t mapWidget,
                                          std::uintptr_t a2,
                                          std::uintptr_t a3) {
    reload_visual_settings_if_changed();
    if (g_idLabelStyleEnabled) {
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        g_mapAttachmentByObjectIndex.clear();
    }
    g_captureMapAttachments.store(g_idLabelStyleEnabled, std::memory_order_release);
    const double result = g_originalFullMapRebuild(mapWidget, a2, a3);
    g_captureMapAttachments.store(false, std::memory_order_release);
    if (g_idLabelStyleEnabled) {
        apply_id_label_style_pass(mapWidget, a2);
        // No stale widget pointers/object indexes should survive a rebuild.
        std::lock_guard<std::mutex> lock(g_mapAttachmentMutex);
        g_mapAttachmentByObjectIndex.clear();
    } else {
        apply_map_label_style_pass(mapWidget, "rebuild-end");
    }
    rebuild_along_labels(mapWidget, a2);
    return result;
}

// The StrokeLayer's circle markers come from its native-owned stroke records.
// Change only Num fields, AFTER map labels have been computed from the intact
// generator output. Preserve Data/Max, record count and source indexes so the
// game can still free all allocations normally and other trails remain intact.
int suppress_hidden_bowl_strokes(
    std::uintptr_t installedStrokeArray,
    const std::array<std::uint64_t, 8>& replacedIndices) {
    if (!installedStrokeArray) return -1;
    ArrayHeader strokes{};
    if (!read_at(installedStrokeArray, strokes) || !strokes.data || strokes.num < 0 ||
        strokes.num > 16384 || strokes.max < strokes.num) return -1;
    int suppressed = 0;
    constexpr std::int32_t zero = 0;
    for (int i = 0; i < strokes.num; ++i) {
        const auto record = strokes.data + static_cast<std::uintptr_t>(i) * 72;
        std::int32_t sourceIndex = -1;
        ArrayHeader points{}, flags{};
        if (!read_at(record + 0x38, sourceIndex) ||
            !read_at(record, points) || !read_at(record + 0x10, flags))
            return -1;
        if (sourceIndex < 0 || sourceIndex >= kMaxSourceRecords ||
            !(replacedIndices[static_cast<std::size_t>(sourceIndex) / 64] &
              (1ULL << (static_cast<std::size_t>(sourceIndex) % 64)))) continue;
        if (points.num < 0 || points.num > 4096 || points.max < points.num ||
            flags.num < 0 || flags.num > 4096 || flags.max < flags.num)
            return -1;
        if (!safe_copy(reinterpret_cast<void*>(record + 8), &zero, sizeof(zero)) ||
            !safe_copy(reinterpret_cast<void*>(record + 0x18), &zero, sizeof(zero)))
            return -1;
        ++suppressed;
    }
    return suppressed;
}

bool plausible_geometry(const std::vector<Vector3D>& p) {
    if (p.size() < 8 || p.size() > kMaxCenterlineBowlPoints) return false;
    for (const auto& q : p) {
        if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)) return false;
        if (std::abs(q.x) > 1e9 || std::abs(q.y) > 1e9 || std::abs(q.z) > 1e9) return false;
    }
    return true;
}

// For each elevation slice through the perimeter, intersect the 3-D boundary
// edges with that Z level, then take the midpoint of the widest intersecting
// pair. This produces descending centreline vertices, without modifying world
// trails or needing a navmesh. It is an approximation for highly concave bowls.
std::vector<Vector3D> slice_centerline(const std::vector<Vector3D>& ring) {
    std::vector<Vector3D> result;
    if (!plausible_geometry(ring)) return result;
    double minZ = ring.front().z, maxZ = minZ;
    for (const auto& p : ring) {
        minZ = std::min(minZ, p.z);
        maxZ = std::max(maxZ, p.z);
    }
    const double relief = maxZ - minZ;
    if (relief < 200.0 || !std::isfinite(relief)) return result;

    struct Cross { double x, y; };
    for (int s = 0; s < kCenterlineSlices; ++s) {
        // Avoid apex/end degeneracy, so two boundary intersections are available.
        const double fraction = 0.02 + 0.96 * static_cast<double>(s) / (kCenterlineSlices - 1);
        const double elevation = maxZ - relief * fraction;
        std::vector<Cross> intersections;
        intersections.reserve(ring.size());
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const auto& a = ring[i];
            const auto& b = ring[(i + 1) % ring.size()];
            const double dz = b.z - a.z;
            if (std::abs(dz) < 1e-9) continue;
            const double t = (elevation - a.z) / dz;
            if (t >= 0.0 && t < 1.0) {
                intersections.push_back({a.x + t * (b.x - a.x),
                                         a.y + t * (b.y - a.y)});
            }
        }
        if (intersections.size() < 2) continue;
        double widest = -1.0;
        Cross center{};
        for (std::size_t i = 0; i < intersections.size(); ++i) {
            for (std::size_t j = i + 1; j < intersections.size(); ++j) {
                const double dx = intersections[i].x - intersections[j].x;
                const double dy = intersections[i].y - intersections[j].y;
                const double d2 = dx * dx + dy * dy;
                if (d2 > widest) {
                    widest = d2;
                    center = {(intersections[i].x + intersections[j].x) * 0.5,
                              (intersections[i].y + intersections[j].y) * 0.5};
                }
            }
        }
        if (widest < 1.0) continue;
        result.push_back({center.x, center.y, elevation});
    }
    if (result.size() < 8) return {};
    // Softly smooth XY, preserving strict top-to-bottom elevation order.
    std::vector<Vector3D> smooth = result;
    for (std::size_t i = 1; i + 1 < result.size(); ++i) {
        smooth[i].x = (result[i-1].x + 2 * result[i].x + result[i+1].x) * 0.25;
        smooth[i].y = (result[i-1].y + 2 * result[i].y + result[i+1].y) * 0.25;
    }
    // Reject impossible output rather than forwarding it to native renderer.
    for (const auto& p : smooth) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return {};
    }
    return smooth;
}

// Check the *live* geometry-record fields before changing any data. A wrong
// table stride usually produces many invalid TArray headers or bool flags.
// This is intentionally tolerant of empty records and unknown shape types;
// individual bowls are still checked with plausible_geometry().
bool plausible_source_record_table(const std::vector<std::byte>& records,
                                   std::int32_t count, int& malformed) {
    malformed = 0;
    if (count < 1 || count > kMaxSourceRecords ||
        records.size() != static_cast<std::size_t>(count) * kSourceRecordBytes)
        return false;
    for (int i = 0; i < count; ++i) {
        const auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        ArrayHeader points{};
        std::uint8_t closed = 0;
        std::memcpy(&points, record + 24, sizeof(points));
        std::memcpy(&closed, record + 40, sizeof(closed));
        if (closed > 1 || points.num < 0 || points.max < points.num ||
            points.max > 1000000 ||
            (points.num > 0 && (points.data < 0x10000 || (points.data & 7) != 0)))
            ++malformed;
    }
    return malformed <= std::max(3, count / 4);
}

// Every invocation is synchronous. Build private shallow copies of the source
// context + 144-byte record table, with owned centreline arrays. Never modify
// the game's actual input array, world geometry, or persistent resort data.
unsigned char __fastcall hooked_generator(std::uintptr_t mapWidget,
                                          std::uintptr_t sourceContext,
                                          unsigned char rebuildMode,
                                          std::uintptr_t output) {
    reload_visual_settings_if_changed();
    // This is the native map's dedicated LabelCanvas, not a global UMG panel.
    std::uintptr_t labelCanvas = 0;
    if (mapWidget && read_at(mapWidget + kMapLabelCanvasOffset, labelCanvas) && labelCanvas)
        g_activeLabelCanvas.store(labelCanvas, std::memory_order_release);
    // Native ID mode does not need per-record FText name extraction.
    if (!g_idLabelStyleEnabled) refresh_bowl_names(sourceContext);
    if (!sourceContext) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }

    ArrayHeader originals{};
    if (!read_at(sourceContext + 112, originals) || !originals.data ||
        originals.num < 5 || originals.num > kMaxSourceRecords ||
        originals.max < originals.num) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }
    alignas(16) std::array<std::byte, kSourceContextBytes> context{};
    std::vector<std::byte> records(static_cast<std::size_t>(originals.num) * kSourceRecordBytes);
    if (!safe_copy(context.data(), reinterpret_cast<const void*>(sourceContext), context.size()) ||
        !safe_copy(records.data(), reinterpret_cast<const void*>(originals.data), records.size())) {
        publish_bowl_indices({});
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }

    int malformedSourceRecords = 0;
    if (!plausible_source_record_table(records, originals.num, malformedSourceRecords)) {
        publish_bowl_indices({});
        write_status("LAYOUT runtime source-record check failed: malformed=" +
                     std::to_string(malformedSourceRecords) +
                     " of " + std::to_string(originals.num) +
                     "; passing map through unchanged.");
        return g_original(mapWidget, sourceContext, rebuildMode, output);
    }
    std::vector<std::vector<Vector3D>> paths(static_cast<std::size_t>(originals.num));
    int bowlCount = 0, replaced = 0;
    std::array<std::uint64_t, 8> replacedIndices{};
    for (int i = 0; i < originals.num; ++i) {
        auto* record = records.data() + static_cast<std::size_t>(i) * kSourceRecordBytes;
        std::uint8_t shape = 0, closed = 0;
        ArrayHeader points{};
        std::memcpy(&shape, record, 1);
        std::memcpy(&points, record + 24, sizeof(points));
        std::memcpy(&closed, record + 40, 1);
        // Closed multi-point records represent bowls; two-point shape-1
        // records represent lift paths in the supported native layout.
        if (shape != 0 || closed != 1 || points.num < 8 ||
            points.num > kMaxCenterlineBowlPoints || points.max < points.num ||
            !points.data) continue;
        ++bowlCount;
        std::vector<Vector3D> ring(static_cast<std::size_t>(points.num));
        if (!safe_copy(ring.data(), reinterpret_cast<const void*>(points.data),
                       ring.size() * sizeof(Vector3D)) || !plausible_geometry(ring)) continue;

        auto& path = paths[static_cast<std::size_t>(i)];
        path = slice_centerline(ring);
        if (path.size() < 2 || path.size() > 512) continue;

        const std::uintptr_t newData = reinterpret_cast<std::uintptr_t>(path.data());
        const auto newCount = static_cast<std::int32_t>(path.size());
        const std::uint8_t open = 0;
        std::memcpy(record + 24, &newData, sizeof(newData));
        std::memcpy(record + 32, &newCount, sizeof(newCount));
        std::memcpy(record + 36, &newCount, sizeof(newCount));
        std::memcpy(record + 40, &open, sizeof(open));
        ++replaced;
        replacedIndices[static_cast<std::size_t>(i) / 64] |=
            1ULL << (static_cast<std::size_t>(i) % 64);
    }

    auto patched = originals;
    patched.data = reinterpret_cast<std::uintptr_t>(records.data());
    patched.max = originals.num;
    std::memcpy(context.data() + 112, &patched, sizeof(patched));
    const auto call = g_mapCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (call <= 12) {
        write_status("Map call " + std::to_string(call) +
                     ": closed_bowls=" + std::to_string(bowlCount) +
                     ", replaced=" + std::to_string(replaced) +
                     ", view_mode=" + std::to_string(static_cast<int>(rebuildMode)));
    }
    // The original function consumes these arrays synchronously and generates
    // the game's own map stroke objects. All temporary storage is still alive.
    const auto result = g_original(mapWidget,
        reinterpret_cast<std::uintptr_t>(context.data()), rebuildMode, output);
    if (result != 0) {
        // CRITICAL: do not blank point arrays here. The parent map full-rebuild
        // function still reads them to place trail-name labels. Hidden-mode
        // suppression is deferred to hooked_install_map_strokes instead.
        publish_bowl_indices(replacedIndices);
        std::uintptr_t layer = 0;
        if (read_at(mapWidget + kMapStrokeLayerOffset, layer) && layer)
            g_mapStrokeLayer.store(layer, std::memory_order_release);
    } else {
        publish_bowl_indices({});
    }
    return result;
}

// Size of a reflected function's parameters, including its return value.
std::size_t parameter_bytes(RC::Unreal::UFunction* fn) {
    std::size_t end = 0;
    // Parameters are the function's own properties (no super class).
    for (RC::Unreal::FProperty* property : RC::Unreal::TFieldRange<RC::Unreal::FProperty>(
             fn, RC::Unreal::EFieldIterationFlags::IncludeDeprecated))
        end = std::max(end, static_cast<std::size_t>(property->GetOffset_Internal() +
                                                     property->GetSize()));
    return end;
}

// Look up what is needed to find the legend panel on screen. Optional: if
// anything is missing, names may be drawn over the legend.
void resolve_legend_functions() {
    const auto find = [](const wchar_t* path) {
        return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
            nullptr, nullptr, path);
    };
    g_along.getGeometry = find(L"/Script/UMG.Widget:GetCachedGeometry");
    g_along.getLocalSize = find(L"/Script/UMG.SlateBlueprintLibrary:GetLocalSize");
    g_along.localToAbsolute = find(L"/Script/UMG.SlateBlueprintLibrary:LocalToAbsolute");
    g_along.absoluteToLocal = find(L"/Script/UMG.SlateBlueprintLibrary:AbsoluteToLocal");
    g_along.slateLibrary = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/UMG.Default__SlateBlueprintLibrary"));
    auto* mapClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/SkiResortSimulator.ResortMapViewWidget"));
    auto* legend = mapClass ? mapClass->GetPropertyByNameInChain(STR("LegendPanel")) : nullptr;
    const std::size_t bytes = g_along.getGeometry ? parameter_bytes(g_along.getGeometry) : 0;
    if (!legend || !g_along.slateLibrary || !g_along.getLocalSize || !g_along.localToAbsolute ||
        !g_along.absoluteToLocal || bytes < 16 || bytes % 8 != 0 || bytes > 0xC0 ||
        parameter_bytes(g_along.getLocalSize) != bytes + sizeof(Vector2D) ||
        parameter_bytes(g_along.localToAbsolute) != bytes + 2 * sizeof(Vector2D) ||
        parameter_bytes(g_along.absoluteToLocal) != bytes + 2 * sizeof(Vector2D)) {
        write_status("WARNING: Legend panel lookup unavailable; trail names may cover the legend.");
        return;
    }
    g_along.legendOffset = static_cast<std::size_t>(legend->GetOffset_Internal());
    g_along.geometryBytes = bytes;
}

// Look up what names along trails need beyond the bowl-label styling. Returns
// false (leaving the game's label positions alone) if anything is missing.
bool resolve_along_label_functions() {
    if (!g_layout.ready) return false;
    struct Lookup { RC::Unreal::UFunction** target; const wchar_t* path; std::size_t bytes; };
    const Lookup lookups[] = {
        {&g_along.setAngle, L"/Script/UMG.Widget:SetRenderTransformAngle", sizeof(float)},
        {&g_along.setPivot, L"/Script/UMG.Widget:SetRenderTransformPivot", sizeof(Vector2D)},
        {&g_along.setTranslation, L"/Script/UMG.Widget:SetRenderTranslation", sizeof(Vector2D)},
        {&g_along.setVisibility, L"/Script/UMG.Widget:SetVisibility", 1},
        {&g_along.getVisibility, L"/Script/UMG.Widget:GetVisibility", 1},
        {&g_along.prepass, L"/Script/UMG.Widget:ForceLayoutPrepass", 0},
        {&g_along.getDesiredSize, L"/Script/UMG.Widget:GetDesiredSize", sizeof(Vector2D)},
        {&g_along.setPosition, L"/Script/UMG.CanvasPanelSlot:SetPosition", sizeof(Vector2D)},
        {&g_along.getViewportSize, L"/Script/UMG.WidgetLayoutLibrary:GetViewportSize",
         sizeof(ViewportSizeParams)},
        {&g_along.getViewportScale, L"/Script/UMG.WidgetLayoutLibrary:GetViewportScale",
         offsetof(ViewportScaleParams, result) + sizeof(float)},
    };
    for (const auto& item : lookups) {
        *item.target = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
            nullptr, nullptr, item.path);
        if (!*item.target || parameter_bytes(*item.target) != item.bytes) {
            std::string name;
            for (const wchar_t* c = item.path; *c; ++c) name.push_back(static_cast<char>(*c));
            write_status("WARNING: " + name + " missing or changed; trail names keep the "
                         "game's positions.");
            return false;
        }
    }
    g_along.layoutLibrary = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UObject*>(
        nullptr, nullptr, STR("/Script/UMG.Default__WidgetLayoutLibrary"));
    auto* widgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
        nullptr, nullptr, STR("/Script/UMG.Widget"));
    auto* visibility = widgetClass ? widgetClass->GetPropertyByNameInChain(STR("Visibility")) : nullptr;
    if (!g_along.layoutLibrary || !visibility) {
        write_status("WARNING: UMG layout library or Widget.Visibility missing; trail names "
                     "keep the game's positions.");
        return false;
    }
    g_along.visibilityOffset = static_cast<std::size_t>(visibility->GetOffset_Internal());
    resolve_legend_functions();
    return true;
}

// Read the UMG/Slate layouts that label styling depends on from reflection,
// and check that each reflected UMG function's parameters have the size the
// parameter buffers below assume. Any failure leaves label styling off (the
// map line features are unaffected) and logs what did not match.
bool resolve_engine_layout() {
    using RC::Unreal::FStructProperty;
    using RC::Unreal::UStruct;
    std::string failure;
    const auto fail = [&](const std::string& what) {
        if (failure.empty()) failure = what;
        return false;
    };
    // Offset (and optionally size) of a named property of a class or struct.
    const auto narrow = [](const wchar_t* text) {
        std::string out;
        for (; *text; ++text) out.push_back(*text < 128 ? static_cast<char>(*text) : '?');
        return out;
    };
    const auto field = [&](UStruct* owner, const wchar_t* name, std::size_t& offset,
                           std::size_t* size = nullptr, UStruct** inner = nullptr) {
        auto* property = owner ? owner->GetPropertyByNameInChain(name) : nullptr;
        if (!property) return fail("missing property " + narrow(name));
        offset = static_cast<std::size_t>(property->GetOffset_Internal());
        if (size) *size = static_cast<std::size_t>(property->GetSize());
        if (inner) {
            auto* asStruct = RC::Unreal::CastField<FStructProperty>(property);
            *inner = asStruct ? static_cast<UStruct*>(asStruct->GetStruct().Get()) : nullptr;
            if (!*inner) return fail("property is not a struct: " + narrow(name));
        }
        return true;
    };
    const auto cls = [](const wchar_t* path) {
        return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(nullptr, nullptr, path);
    };
    auto* widgetTreeClass = cls(STR("/Script/UMG.WidgetTree"));
    auto* widgetClass = cls(STR("/Script/UMG.Widget"));

    EngineLayout layout{};
    UStruct* fontStruct = nullptr;
    UStruct* fontOutline = nullptr;
    UStruct* brushStruct = nullptr;
    UStruct* tintStruct = nullptr;
    UStruct* brushOutline = nullptr;
    std::size_t fontOutlineOffset = 0, outlineSizeOffset = 0, outlineColorOffset = 0;
    std::size_t tintOffset = 0, specifiedOffset = 0, ruleOffset = 0;
    std::size_t brushOutlineOffset = 0, radiiOffset = 0, widthOffset = 0;
    std::size_t ignored = 0;
    bool ok =
        field(g_userWidgetClass, STR("WidgetTree"), layout.userWidgetTree) &&
        field(widgetTreeClass, STR("RootWidget"), layout.widgetTreeRoot) &&
        field(widgetClass, STR("Slot"), layout.widgetSlot) &&
        field(g_canvasSlotClass, STR("LayoutData"), layout.slotLayout, &layout.slotLayoutSize) &&
        field(g_canvasSlotClass, STR("bAutoSize"), layout.slotAutoSize) &&
        field(g_canvasSlotClass, STR("ZOrder"), layout.slotZOrder) &&
        field(g_textBlockClass, STR("Font"), ignored, &layout.fontSize, &fontStruct) &&
        field(fontStruct, STR("OutlineSettings"), fontOutlineOffset, nullptr, &fontOutline) &&
        field(fontOutline, STR("OutlineSize"), outlineSizeOffset) &&
        field(fontOutline, STR("OutlineColor"), outlineColorOffset) &&
        field(g_borderClass, STR("Background"), ignored, &layout.brushSize, &brushStruct) &&
        field(brushStruct, STR("TintColor"), tintOffset, nullptr, &tintStruct) &&
        field(tintStruct, STR("SpecifiedColor"), specifiedOffset) &&
        field(tintStruct, STR("ColorUseRule"), ruleOffset) &&
        field(brushStruct, STR("DrawAs"), layout.brushDrawAs) &&
        field(brushStruct, STR("OutlineSettings"), brushOutlineOffset, nullptr, &brushOutline) &&
        field(brushOutline, STR("CornerRadii"), radiiOffset, &layout.brushCornerRadiiSize) &&
        field(brushOutline, STR("Width"), widthOffset);
    if (ok) {
        layout.fontOutlineSize = fontOutlineOffset + outlineSizeOffset;
        layout.fontOutlineColor = fontOutlineOffset + outlineColorOffset;
        layout.brushTintColor = tintOffset + specifiedOffset;
        layout.brushTintRule = tintOffset + ruleOffset;
        layout.brushCornerRadii = brushOutlineOffset + radiiOffset;
        layout.brushOutlineWidth = brushOutlineOffset + widthOffset;
        // Every write into the font and brush buffers must fit inside them,
        // and FSlateColor must still be colour + rule (SlateColorParam).
        ok = (layout.fontSize >= layout.fontOutlineColor + 16 &&
              layout.fontSize >= layout.fontOutlineSize + 4 && layout.fontSize <= 0x400 &&
              layout.brushSize >= layout.brushTintColor + 16 &&
              layout.brushSize > layout.brushTintRule && layout.brushSize > layout.brushDrawAs &&
              layout.brushSize >= layout.brushCornerRadii + layout.brushCornerRadiiSize &&
              layout.brushSize >= layout.brushOutlineWidth + 4 && layout.brushSize <= 0x400 &&
              layout.slotLayoutSize > 0 && layout.slotLayoutSize <= 0x200 &&
              specifiedOffset == 0 && ruleOffset == offsetof(SlateColorParam, colorUseRule))
            || fail("unexpected font/brush/slate-colour layout");
    }
    // Parameter sizes of every reflected UMG function the plugin calls.
    const auto params = [&](RC::Unreal::UFunction* fn, const char* name, std::size_t expected) {
        if (!fn) return fail(std::string("missing function ") + name);
        const std::size_t end = parameter_bytes(fn);
        if (end != expected)
            return fail(std::string(name) + " parameters are " + std::to_string(end) +
                        " bytes, expected " + std::to_string(expected));
        return true;
    };
    ok = ok &&
        params(g_setFontFn, "TextBlock.SetFont", layout.fontSize) &&
        params(g_setColorFn, "TextBlock.SetColorAndOpacity", sizeof(SlateColorParam)) &&
        params(g_getParentFn, "Widget.GetParent", sizeof(void*)) &&
        params(g_getChildrenCountFn, "PanelWidget.GetChildrenCount", sizeof(std::int32_t)) &&
        params(g_getChildAtFn, "PanelWidget.GetChildAt", sizeof(GetPanelChildParams)) &&
        params(g_panelRemoveChildFn, "PanelWidget.RemoveChild",
               offsetof(RemoveChildParams, result) + 1) &&
        params(g_canvasAddChildFn, "CanvasPanel.AddChildToCanvas", sizeof(CanvasAddChildParams)) &&
        params(g_borderSetContentFn, "ContentWidget.SetContent", sizeof(CanvasAddChildParams)) &&
        params(g_borderSetBrushFn, "Border.SetBrush", layout.brushSize) &&
        params(g_borderSetPaddingFn, "Border.SetPadding", sizeof(MarginParam)) &&
        params(g_canvasSlotSetLayoutFn, "CanvasPanelSlot.SetLayout", layout.slotLayoutSize) &&
        params(g_canvasSlotSetAutoSizeFn, "CanvasPanelSlot.SetAutoSize", 1) &&
        params(g_canvasSlotSetZOrderFn, "CanvasPanelSlot.SetZOrder", sizeof(std::int32_t));
    if (!ok) {
        write_status("WARNING: Engine layout check failed (" + failure +
                     "); bowl label styling disabled. Map lines are unaffected.");
        return false;
    }
    layout.ready = true;
    g_layout = layout;
    const auto hex = [](std::size_t v) { std::ostringstream ss; ss << "0x" << std::hex << v; return ss.str(); };
    write_status("Engine layout from reflection: WidgetTree=" + hex(layout.userWidgetTree) +
                 " Root=" + hex(layout.widgetTreeRoot) + " Slot=" + hex(layout.widgetSlot) +
                 " CanvasSlot=" + hex(layout.slotLayout) + "/" + hex(layout.slotAutoSize) +
                 "/" + hex(layout.slotZOrder) + " Font=" + hex(layout.fontSize) +
                 " Brush=" + hex(layout.brushSize) + "; 13 UMG parameter checks passed.");
    return true;
}

} // namespace

class ResortMapViewTweaks final : public RC::CppUserModBase {
public:
    ResortMapViewTweaks() : RC::CppUserModBase() {
        ModName = STR("ResortMapViewTweaks");
        ModVersion = STR("1.4.0");
        ModDescription = STR("Configurable bowl centrelines, bowl labels and trail-name placement");
        ModAuthors = STR("Resort Map View Tweaks project");
        // Do not touch logs here: INI settings are loaded in on_unreal_init().
        // Logging is strictly opt-in via debug=true in the mod-root INI.
    }

    void on_unreal_init() override {
        if (m_hooked) return;
        load_mod_settings();
        // Establish the initial INI state; subsequent map opens only re-read
        // when the file timestamp or size has changed.
        {
            std::lock_guard<std::mutex> lock(g_visualReloadMutex);
            g_visualIniStampValid = current_ini_stamp(g_visualIniTimestamp,
                                                      g_visualIniBytes);
        }
        // Resolve all five native entrypoints before modifying any game code.
        const bool mapFunctionsResolved = resolve_native_functions(g_nativeFunctions);
        // Independent of the map hooks: only patches widget data on request.
        resolve_spinner_style_helper();
        if (!mapFunctionsResolved) return;
        const std::uintptr_t address = g_nativeFunctions.generator;
        MH_STATUS status = MH_Initialize();
        if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            write_status("ERROR: MH_Initialize failed: " + std::to_string(status));
            return;
        }
        m_minhookReady = true;
        g_hookAddress = reinterpret_cast<void*>(address);
        status = MH_CreateHook(g_hookAddress,
                               reinterpret_cast<void*>(&hooked_generator),
                               reinterpret_cast<void**>(&g_original));
        if (status != MH_OK) {
            write_status("ERROR: MH_CreateHook failed: " + std::to_string(status));
            return;
        }
        m_hookCreated = true;
        status = MH_EnableHook(g_hookAddress);
        if (status != MH_OK) {
            write_status("ERROR: MH_EnableHook failed: " + std::to_string(status));
            return;
        }
        m_hooked = true;
        write_status("Map geometry hook enabled.");
        { // All line modes are available after an in-game Apply.
            g_paintLineAddress = reinterpret_cast<void*>(g_nativeFunctions.paintLine);
            if (!is_executable_address(g_paintLineAddress)) {
                write_status("WARNING: Map paint-line function invalid; bowl lines may remain solid.");
            } else {
                status = MH_CreateHook(g_paintLineAddress,
                            reinterpret_cast<void*>(&hooked_paint_line),
                            reinterpret_cast<void**>(&g_originalPaintLine));
                if (status != MH_OK) {
                    write_status("WARNING: Paint-line hook create failed (" +
                                 std::to_string(status) + "); bowl lines may remain solid.");
                } else {
                    m_paintHookCreated = true;
                    status = MH_EnableHook(g_paintLineAddress);
                    if (status == MH_OK) {
                        m_paintHooked = true;
                        write_status(std::string("Bowl paint-line hook enabled: ") + line_style_name(g_strokeStyle));
                    } else {
                        write_status("WARNING: Paint-line hook enable failed (" +
                                     std::to_string(status) + "); bowl lines may remain solid.");
                    }
                }
            }
        }
        { // All three text modes explicitly style bowl labels.
            g_textBlockClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock"));
            g_panelWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget"));
            g_userWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.UserWidget"));
            g_richTextBlockClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                nullptr, nullptr, STR("/Script/UMG.RichTextBlock"));
            { // Prepare box-label UMG functions for later style changes.
                g_canvasPanelClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
                g_canvasSlotClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.CanvasPanelSlot"));
                g_borderClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.Border"));
                g_contentWidgetClass = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UClass*>(
                    nullptr, nullptr, STR("/Script/UMG.ContentWidget"));
                const auto func = [](const wchar_t* name) {
                    return RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                        nullptr, nullptr, name);
                };
                g_getParentFn = func(L"/Script/UMG.Widget:GetParent");
                g_canvasAddChildFn = func(L"/Script/UMG.CanvasPanel:AddChildToCanvas");
                g_borderSetContentFn = func(L"/Script/UMG.ContentWidget:SetContent");
                g_borderSetBrushFn = func(L"/Script/UMG.Border:SetBrush");
                g_borderSetPaddingFn = func(L"/Script/UMG.Border:SetPadding");
                g_contentSetContentFn = func(L"/Script/UMG.ContentWidget:SetContent");
                g_panelRemoveChildFn = func(L"/Script/UMG.PanelWidget:RemoveChild");
                g_canvasSlotSetLayoutFn = func(L"/Script/UMG.CanvasPanelSlot:SetLayout");
                g_canvasSlotSetAutoSizeFn = func(L"/Script/UMG.CanvasPanelSlot:SetAutoSize");
                g_canvasSlotSetZOrderFn = func(L"/Script/UMG.CanvasPanelSlot:SetZOrder");
                write_status("Boxed-label reflection: Canvas=" +
                    std::to_string(g_canvasPanelClass != nullptr) +
                    " Slot=" + std::to_string(g_canvasSlotClass != nullptr) +
                    " Border=" + std::to_string(g_borderClass != nullptr) +
                    " SetBrush=" + std::to_string(g_borderSetBrushFn != nullptr) +
                    " AddChild=" + std::to_string(g_canvasAddChildFn != nullptr) +
                    " ContentWidget=" + std::to_string(g_contentWidgetClass != nullptr) +
                    " ContentSet=" + std::to_string(g_contentSetContentFn != nullptr) +
                    " PanelRemove=" + std::to_string(g_panelRemoveChildFn != nullptr));
            }
            g_setFontFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock:SetFont"));
            g_setColorFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.TextBlock:SetColorAndOpacity"));
            g_getChildrenCountFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget:GetChildrenCount"));
            g_getChildAtFn = RC::Unreal::UObjectGlobals::StaticFindObject<RC::Unreal::UFunction*>(
                nullptr, nullptr, STR("/Script/UMG.PanelWidget:GetChildAt"));
            resolve_engine_layout();
            if (!g_textBlockClass || !g_panelWidgetClass || !g_setFontFn ||
                !g_setColorFn || !g_getChildrenCountFn || !g_getChildAtFn) {
                write_status("WARNING: Required UMG reflection not found; label text may remain default.");
                write_status("  TextBlock=" + std::to_string(g_textBlockClass != nullptr) +
                             " PanelWidget=" + std::to_string(g_panelWidgetClass != nullptr) +
                             " SetFont=" + std::to_string(g_setFontFn != nullptr) +
                             " SetColor=" + std::to_string(g_setColorFn != nullptr) +
                             " Count=" + std::to_string(g_getChildrenCountFn != nullptr) +
                             " GetChildAt=" + std::to_string(g_getChildAtFn != nullptr));
            }
        }
        // Needed for hidden-mode marker suppression EVEN when text=default.
        // This function runs after the label builder has consumed the original
        // projected data, so it is safe to blank bowl stroke points here.
        { // Required for label placement and the Hidden mode at any time.
            g_installMapStrokesAddress = reinterpret_cast<void*>(g_nativeFunctions.installMapStrokes);
            if (!is_executable_address(g_installMapStrokesAddress)) {
                write_status("WARNING: Map stroke installer not executable; hidden markers may remain visible.");
            } else {
                status = MH_CreateHook(g_installMapStrokesAddress,
                    reinterpret_cast<void*>(&hooked_install_map_strokes),
                    reinterpret_cast<void**>(&g_originalInstallMapStrokes));
                if (status != MH_OK) {
                    write_status("WARNING: Map stroke installer hook creation failed: " + std::to_string(status));
                } else {
                    m_labelHookCreated = true;
                    status = MH_EnableHook(g_installMapStrokesAddress);
                    if (status == MH_OK) {
                        m_labelHooked = true;
                        write_status("Post-label map stroke installation hook enabled.");
                    } else write_status("WARNING: Map stroke installer hook enable failed: " + std::to_string(status));
                }
            }
        }
        // The attachment hook serves both identification modes: native-ID
        // captures widget identities; name-based mode primes text styling.
        if (g_textBlockClass && g_setFontFn && g_setColorFn) {
            g_addMapLabelAddress = reinterpret_cast<void*>(g_nativeFunctions.addMapLabel);
            if (is_executable_address(g_addMapLabelAddress)) {
                status = MH_CreateHook(g_addMapLabelAddress,
                    reinterpret_cast<void*>(&hooked_add_map_label),
                    reinterpret_cast<void**>(&g_originalAddMapLabel));
                if (status == MH_OK) {
                    m_addLabelHookCreated = true;
                    status = MH_EnableHook(g_addMapLabelAddress);
                    if (status == MH_OK) {
                        m_addLabelHooked = true;
                        write_status(g_idLabelStyleEnabled
                            ? "Map-label attachment capture enabled (ID default)."
                            : "Pre-attachment name-style hook enabled.");
                    } else write_status("WARNING: Pre-attachment label hook enable failed: " +
                                        std::to_string(status));
                } else write_status("WARNING: Pre-attachment label hook create failed: " +
                                    std::to_string(status));
            } else write_status("WARNING: Label attachment function is not executable.");
        }
        // Rebuild-end styling hook is optional; failure to install it does not
        // prevent the stroke-install hook from operating.
        if (g_textBlockClass && g_setFontFn && g_setColorFn) {
            g_fullMapRebuildAddress = reinterpret_cast<void*>(g_nativeFunctions.fullMapRebuild);
            if (is_executable_address(g_fullMapRebuildAddress)) {
                status = MH_CreateHook(g_fullMapRebuildAddress,
                    reinterpret_cast<void*>(&hooked_full_map_rebuild),
                    reinterpret_cast<void**>(&g_originalFullMapRebuild));
                if (status == MH_OK) {
                    m_rebuildHookCreated = true;
                    status = MH_EnableHook(g_fullMapRebuildAddress);
                    if (status == MH_OK) {
                        m_rebuildHooked = true;
                        write_status("Rebuild-end label restyle hook enabled.");
                        install_along_label_hooks();
                    } else write_status("WARNING: Rebuild-end hook enable failed: " +
                                        std::to_string(status));
                } else write_status("WARNING: Rebuild-end hook create failed: " +
                                    std::to_string(status));
            } else write_status("WARNING: Rebuild function is not executable.");
        }
    }

    // Names along trails need the paint, stroke-install and rebuild hooks plus
    // one that follows the camera. If any is missing the feature stays off.
    void install_along_label_hooks() {
        std::uintptr_t camera = 0, symbol = 0;
        if (!m_paintHooked || !m_labelHooked || !resolve_along_label_functions() ||
            !resolve_unique_signature("map_camera_update",
                "48 89 5C 24 20 55 56 57 48 8D AC 24 A0 FE FF FF 48 81 EC 60 02 00 00 "
                "44 0F 29 8C 24 20 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 E0 00 00 00 "
                "48 8B F9 44 0F 28 C9 48 81 C1 78 05 00 00 E8",
                g_codeSpans, g_moduleBase, camera)) {
            write_status("WARNING: Trail names along the line are unavailable.");
            return;
        }
        g_updateMapCameraAddress = reinterpret_cast<void*>(camera);
        m_cameraHookCreated = MH_CreateHook(g_updateMapCameraAddress,
            reinterpret_cast<void*>(&hooked_update_map_camera),
            reinterpret_cast<void**>(&g_originalUpdateMapCamera)) == MH_OK;
        m_cameraHooked = m_cameraHookCreated && MH_EnableHook(g_updateMapCameraAddress) == MH_OK;
        if (!m_cameraHooked) {
            write_status("WARNING: Camera hook failed; trail names along the line are unavailable.");
            return;
        }
        g_along.ready = true;
        write_status("Trail names along the line are available.");
        // Optional: without it, difficulty symbols may show under a name.
        if (!resolve_unique_signature("map_symbol_painter",
                "48 8B C4 48 89 58 10 48 89 78 18 55 48 8D A8 B8 FE FF FF 48 81 EC 40 02 00 00 "
                "0F 29 70 E8 0F 29 78 D8 44 0F 29 40 C8 44 0F 29 48 B8 44 0F 29 50 A8 44 0F 29 58 98 "
                "44 0F 29 60 88 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 C0 00 00 00 4C 8B 01",
                g_codeSpans, g_moduleBase, symbol)) return;
        g_paintSymbolAddress = reinterpret_cast<void*>(symbol);
        m_symbolHookCreated = MH_CreateHook(g_paintSymbolAddress,
            reinterpret_cast<void*>(&hooked_paint_symbol),
            reinterpret_cast<void**>(&g_originalPaintSymbol)) == MH_OK;
        m_symbolHooked = m_symbolHookCreated && MH_EnableHook(g_paintSymbolAddress) == MH_OK;
        write_status(std::string("Difficulty-symbol hook ") + (m_symbolHooked ? "enabled." : "failed."));
    }

    // Called after this mod's own Lua script (Scripts/main.lua) has started.
    void on_lua_start(RC::LuaMadeSimple::Lua& lua,
                      RC::LuaMadeSimple::Lua& main_lua,
                      RC::LuaMadeSimple::Lua& async_lua,
                      RC::LuaMadeSimple::Lua* hook_lua) override {
        lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        main_lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        async_lua.register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        if (hook_lua)
            hook_lua->register_function("ResortMapViewTweaks_StyleSpinner", &lua_style_spinner);
        write_status("Lua bridge registered: ResortMapViewTweaks_StyleSpinner");
    }

    ~ResortMapViewTweaks() override {
        if (m_symbolHooked) MH_DisableHook(g_paintSymbolAddress);
        if (m_symbolHookCreated) MH_RemoveHook(g_paintSymbolAddress);
        if (m_cameraHooked) MH_DisableHook(g_updateMapCameraAddress);
        if (m_cameraHookCreated) MH_RemoveHook(g_updateMapCameraAddress);
        if (m_addLabelHooked) MH_DisableHook(g_addMapLabelAddress);
        if (m_addLabelHookCreated) MH_RemoveHook(g_addMapLabelAddress);
        if (m_rebuildHooked) MH_DisableHook(g_fullMapRebuildAddress);
        if (m_rebuildHookCreated) MH_RemoveHook(g_fullMapRebuildAddress);
        if (m_labelHooked) MH_DisableHook(g_installMapStrokesAddress);
        if (m_labelHookCreated) MH_RemoveHook(g_installMapStrokesAddress);
        if (m_paintHooked) MH_DisableHook(g_paintLineAddress);
        if (m_paintHookCreated) MH_RemoveHook(g_paintLineAddress);
        if (m_hooked) MH_DisableHook(g_hookAddress);
        if (m_hookCreated) MH_RemoveHook(g_hookAddress);
        if (m_minhookReady) MH_Uninitialize();
    }

private:
    bool m_symbolHookCreated = false;
    bool m_symbolHooked = false;
    bool m_cameraHookCreated = false;
    bool m_cameraHooked = false;
    bool m_addLabelHookCreated = false;
    bool m_addLabelHooked = false;
    bool m_rebuildHookCreated = false;
    bool m_rebuildHooked = false;
    bool m_labelHookCreated = false;
    bool m_labelHooked = false;
    bool m_paintHookCreated = false;
    bool m_paintHooked = false;
    bool m_minhookReady = false;
    bool m_hookCreated = false;
    bool m_hooked = false;
};

extern "C" {
    __declspec(dllexport) RC::CppUserModBase* start_mod() {
        return new ResortMapViewTweaks();
    }
    __declspec(dllexport) void uninstall_mod(RC::CppUserModBase* mod) {
        delete mod;
    }
}
