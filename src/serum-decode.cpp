#define __STDC_WANT_LIB_EXT1_ 1

#include "serum-decode.h"

#include <FrameUtil.h>

#include <algorithm>
#include <bitset>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "SerumData.h"
#include "SerumSigning.h"
#include "TimeUtils.h"
#include "serum-accel.h"
#include "serum-version.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#endif

#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
#define strcasecmp _stricmp
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else

#if not defined(__STDC_LIB_EXT1__)

// trivial implementation of the secure string functions if not directly
// supported by the compiler these do not perform all security checks and can be
// improved for sure
int strcpy_s(char* dest, size_t destsz, const char* src) {
  if ((dest == NULL) || (src == NULL)) return 1;
  if (strlen(src) >= destsz) return 1;
  strcpy(dest, src);
  return 0;
}

int strcat_s(char* dest, size_t destsz, const char* src) {
  if ((dest == NULL) || (src == NULL)) return 1;
  if (strlen(dest) + strlen(src) >= destsz) return 1;
  strcat(dest, src);
  return 0;
}

#endif
#endif

#define PUP_TRIGGER_REPEAT_TIMEOUT 500  // 500 ms
#define PUP_TRIGGER_MAX_THRESHOLD 50000
#define MONOCHROME_TRIGGER_ID 65432
#define MONOCHROME_PALETTE_TRIGGER_ID 65431

#pragma warning(disable : 4996)

Serum_LogCallback logCallback = nullptr;
const void* logUserData = nullptr;
static char g_lastErrorMessage[512] = {0};

void Log(const char* format, ...) {
  if (!logCallback) {
    return;
  }

  va_list args;
  va_start(args, format);
  (*(logCallback))(format, args, logUserData);
  va_end(args);
}

static void ClearLastErrorMessage() { g_lastErrorMessage[0] = '\0'; }

static void SetLastErrorMessage(const char* format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(g_lastErrorMessage, sizeof(g_lastErrorMessage), format, args);
  va_end(args);
}

static void EmitFatalDiagnostic(const char* message) {
  Log("%s", message);
  std::fputs(message, stderr);
  std::fputc('\n', stderr);
#if defined(_WIN32) || defined(_WIN64)
  OutputDebugStringA(message);
  OutputDebugStringA("\n");
#endif
}

static void ReportCppException(const char* apiName, const char* what) {
  SetLastErrorMessage("libserum fatal error in %s: %s", apiName, what);
  EmitFatalDiagnostic(g_lastErrorMessage);
}

static void ReportUnknownCppException(const char* apiName) {
  SetLastErrorMessage("libserum fatal error in %s: unknown C++ exception",
                      apiName);
  EmitFatalDiagnostic(g_lastErrorMessage);
}

#if defined(_WIN32) || defined(_WIN64)
static const char* DescribeWindowsExceptionCode(DWORD code) {
  switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
      return "access violation";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
      return "array bounds exceeded";
    case EXCEPTION_BREAKPOINT:
      return "breakpoint";
    case EXCEPTION_DATATYPE_MISALIGNMENT:
      return "datatype misalignment";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
      return "floating point divide by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
      return "illegal instruction";
    case EXCEPTION_IN_PAGE_ERROR:
      return "in-page error";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
      return "integer divide by zero";
    case EXCEPTION_STACK_OVERFLOW:
      return "stack overflow";
    default:
      return "structured exception";
  }
}

static void ReportStructuredException(const char* apiName,
                                      EXCEPTION_POINTERS* exceptionInfo) {
  const DWORD code = exceptionInfo && exceptionInfo->ExceptionRecord
                         ? exceptionInfo->ExceptionRecord->ExceptionCode
                         : 0;
  const void* faultAddress =
      exceptionInfo && exceptionInfo->ExceptionRecord
          ? exceptionInfo->ExceptionRecord->ExceptionAddress
          : nullptr;

  if (code == EXCEPTION_ACCESS_VIOLATION && exceptionInfo != nullptr &&
      exceptionInfo->ExceptionRecord != nullptr &&
      exceptionInfo->ExceptionRecord->NumberParameters >= 2) {
    const ULONG_PTR accessType =
        exceptionInfo->ExceptionRecord->ExceptionInformation[0];
    const void* accessAddress = reinterpret_cast<const void*>(
        exceptionInfo->ExceptionRecord->ExceptionInformation[1]);
    const char* operation = "accessing";
    if (accessType == 0) {
      operation = "reading";
    } else if (accessType == 1) {
      operation = "writing";
    } else if (accessType == 8) {
      operation = "executing";
    }
    SetLastErrorMessage(
        "libserum fatal error in %s: %s (0x%08lx) while %s address %p at %p",
        apiName, DescribeWindowsExceptionCode(code),
        static_cast<unsigned long>(code), operation, accessAddress,
        faultAddress);
  } else {
    SetLastErrorMessage("libserum fatal error in %s: %s (0x%08lx) at %p",
                        apiName, DescribeWindowsExceptionCode(code),
                        static_cast<unsigned long>(code), faultAddress);
  }

  EmitFatalDiagnostic(g_lastErrorMessage);
}

static LONG WINAPI
SerumUnhandledExceptionFilter(EXCEPTION_POINTERS* exceptionInfo) {
  ReportStructuredException("unhandled Windows exception", exceptionInfo);
  return EXCEPTION_CONTINUE_SEARCH;
}

static void EnsureWindowsCrashHandlerInstalled() {
  static std::once_flag installed;
  std::call_once(installed, []() {
    SetUnhandledExceptionFilter(SerumUnhandledExceptionFilter);
  });
}
#endif

static std::recursive_mutex g_serumApiMutex;

#if defined(_WIN32) || defined(_WIN64)
#define SERUM_API_GUARD_START(apiName)                                 \
  ClearLastErrorMessage();                                             \
  EnsureWindowsCrashHandlerInstalled();                                \
  std::lock_guard<std::recursive_mutex> serumApiLock(g_serumApiMutex); \
  try {
#else
#define SERUM_API_GUARD_START(apiName)                                 \
  ClearLastErrorMessage();                                             \
  std::lock_guard<std::recursive_mutex> serumApiLock(g_serumApiMutex); \
  try {
#endif

#define SERUM_API_GUARD_END(apiName, failureValue) \
  }                                                \
  catch (const std::exception& e) {                \
    ReportCppException(apiName, e.what());         \
    return failureValue;                           \
  }                                                \
  catch (...) {                                    \
    ReportUnknownCppException(apiName);            \
    return failureValue;                           \
  }

#define SERUM_API_GUARD_END_VOID(apiName)  \
  }                                        \
  catch (const std::exception& e) {        \
    ReportCppException(apiName, e.what()); \
    return;                                \
  }                                        \
  catch (...) {                            \
    ReportUnknownCppException(apiName);    \
    return;                                \
  }

static bool IsEnvFlagEnabled(const char* name) {
  const char* value = std::getenv(name);
  if (!value || value[0] == '\0') {
    return false;
  }
  return strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0 ||
         strcasecmp(value, "yes") == 0 || strcasecmp(value, "on") == 0;
}

static bool IsLoadTimingEnabled() {
  return IsEnvFlagEnabled("SERUM_PROFILE_LOAD_TIMES");
}

static bool g_profileDynamicHotPaths = false;
static bool g_profileDynamicHotPathsWindowed = false;
static bool g_profileSparseVectors = false;
static uint64_t g_profileRoundTripNs = 0;
static uint64_t g_profileColorizeFrameV2Ns = 0;
static uint64_t g_profileColorizeSpriteV2Ns = 0;
static uint64_t g_profileCheckSpritesV2Ns = 0;
static uint64_t g_profileColorizeCalls = 0;
static uint64_t g_profileIdentifyTotalNs = 0;
static uint64_t g_profileIdentifyNormalNs = 0;
static uint64_t g_profileIdentifySceneNs = 0;
static uint64_t g_profileIdentifyCriticalNs = 0;
static uint64_t g_profileIdentifyNormalCalls = 0;
static uint64_t g_profileIdentifySceneCalls = 0;
static uint64_t g_profileIdentifyCriticalCalls = 0;
static uint64_t g_profileIncomingFrameCalls = 0;
static uint64_t g_profileNoFrameReturns = 0;
static uint64_t g_profileSameFrameReturns = 0;
static uint64_t g_profileLastLoggedInputCount = 0;
static uint64_t g_profilePeakRssBytes = 0;
static uint64_t g_profileStartupStartRssBytes = 0;
static uint64_t g_profileStartupPeakRssBytes = 0;
static const char* g_profileStartupPeakStage = "startup-begin";
static uint32_t g_profileFrameOperationDepth = 0;
static bool g_profileFrameOperationFinished = false;
static std::chrono::steady_clock::time_point g_profileFrameOperationStart;
static bool g_debugFrameTracingInitialized = false;
static bool g_profileLoadTimes = false;
static uint32_t g_debugTargetInputCrc = 0;
static uint32_t g_debugTargetFrameId = 0xffffffffu;
static bool g_debugStageHashes = false;
static uint32_t g_debugCurrentInputCrc = 0;
static bool g_debugTraceAllInputs = false;
static uint32_t g_debugFrameMetaLoggedFor = 0xffffffffu;
static bool g_debugBypassSceneGate = false;
static bool g_debugVerboseIdentify = false;
static bool g_debugVerboseSprites = false;
static bool g_debugVerboseScenes = false;
// Any of the switches above is set, i.e. some log line may quote the input CRC
// or a stage hash. They are only computed then.
static bool g_debugAnyTracing = false;
static std::vector<std::pair<uint8_t, uint8_t>> g_criticalTriggerMaskShapes;

static SerumData g_serumData;

// The frame the ROM delivers, as opposed to the two colour planes.
//
// For every layout but one the ROM frame has the geometry of the original
// plane. An `is256x64` project is the exception: its ROM frame is 256x64 while
// the header still describes a 128x32 original plane and a 256x64 extra one.
// There the extra plane is the one that matches the ROM frame pixel for pixel,
// and it is the only plane there is: libserum does not downscale, so the
// 128x32 one is never rendered and what the file stores for it is not used.
//
// Everything that indexes, sizes, copies or hashes the ROM frame -- frame
// identification, sprite detection, the shade lookups of the render passes,
// the monochrome fallback, the copy kept for a later re-render -- has to go
// through these rather than through fwidth/fheight.
static inline uint32_t NativeFrameWidth(void) {
  return g_serumData.is256x64 ? 256u : g_serumData.fwidth;
}
static inline uint32_t NativeFrameHeight(void) {
  return g_serumData.is256x64 ? 64u : g_serumData.fheight;
}
static inline uint32_t NativeFramePixels(void) {
  return NativeFrameWidth() * NativeFrameHeight();
}
// True when the extra plane has the ROM frame's own geometry, so it reads the
// ROM shade 1:1 and sprites land in it at their detected position unscaled.
// It is then also the only plane that is ever rendered.
static inline bool ExtraPlaneIsNative(void) { return g_serumData.is256x64; }
uint16_t sceneFrameCount = 0;
uint16_t sceneCurrentFrame = 0;
// A scene played back and forth (FLAG_SCENE_BACK_AND_FORTH) is on its way
// back, in the frame group sceneGroup.
bool sceneBackward = false;
uint8_t sceneGroup = 1;
uint16_t sceneDurationPerFrame = 0;
bool sceneInterruptable = false;
bool sceneStartImmediately = false;
bool sceneIsLastForegroundFrame = false;
bool sceneIsLastBackgroundFrame = false;
uint8_t sceneRepeatCount = 0;
uint8_t sceneOptionFlags = 0;
uint32_t sceneEndHoldUntilMs = 0;
uint32_t sceneEndHoldDurationMs = 0;
uint32_t sceneNextFrameAtMs = 0;
// The scene that starts when the running one has finished, -1 for none: the
// running scene then holds its last frame (sceneEndHoldUntilMs) instead of its
// finish mode.
int32_t sceneFollowUpId = -1;
// A scene that starts with the next frame (SERUM_SCENE_START_WITH_NEXT_FRAME)
// and is waiting for it, -1 for none; nothing of it plays until then
// (sceneFrameCount is 0). scenePendingFrameId is the frame that triggered it,
// scenePendingInterruptable whether an identified frame drops it.
int32_t scenePendingId = -1;
uint32_t scenePendingFrameId = 0;
bool scenePendingInterruptable = false;
uint8_t sceneFrame[256 * 64] = {0};
uint8_t lastFrame[256 * 64] = {0};
uint32_t lastFrameId = 0;  // last frame ID identified
uint16_t sceneBackgroundFrame[256 * 64] = {0};
uint16_t sceneBackgroundWidth = 0;
uint16_t sceneBackgroundHeight = 0;
bool monochromeMode = false;
bool monochromePaletteMode = false;
bool showStatusMessages = false;
bool keepTriggersInternal = false;

const uint32_t MAX_FRAME_WIDTH = 256;
const uint32_t MAX_FRAME_HEIGHT = 64;

const uint32_t MAX_NUMBER_FRAMES = 0x7fffffff;

const uint16_t grayscale_4[4] = {
    0x0000,  // Black (0, 0, 0)
    0x528A,  // Dark grey (~1/3 intensity)
    0xA514,  // Light grey (~2/3 intensity)
    0xFFFF   // White (31, 63, 31)
};

const uint16_t grayscale_16[16] = {
    0x0000,  // Black (0, 0, 0)
    0x1082,  // 1/15
    0x2104,  // 2/15
    0x3186,  // 3/15
    0x4208,  // 4/15
    0x528A,  // 5/15
    0x630C,  // 6/15
    0x738E,  // 7/15
    0x8410,  // 8/15
    0x9492,  // 9/15
    0xA514,  // 10/15
    0xB596,  // 11/15
    0xC618,  // 12/15
    0xD69A,  // 13/15
    0xE71C,  // 14/15
    0xFFFF   // White (31, 63, 31)
};

extern bool cromloaded;
extern uint32_t lastfound;
uint32_t calc_crc32(uint8_t* source, uint8_t mask, uint32_t n, uint8_t Shape);
uint32_t crc32_fast(uint8_t* s, uint32_t n);
static uint64_t MakeFrameSignature(uint8_t mask, uint8_t shape, uint32_t hash);
static bool DebugTraceMatches(uint32_t inputCrc, uint32_t frameId);
static bool DebugFrameTracingRequested();
static bool DebugIdentifyVerboseEnabled();

static void BeginProfileFrameOperation(void) {
  if (!g_profileDynamicHotPaths) {
    return;
  }
  if (g_profileFrameOperationDepth++ == 0) {
    g_profileFrameOperationStart = std::chrono::steady_clock::now();
    g_profileFrameOperationFinished = false;
  }
}

static void FinishProfileRenderedFrameOperationMaybe(void) {
  if (!g_profileDynamicHotPaths || g_profileFrameOperationDepth == 0 ||
      g_profileFrameOperationFinished) {
    return;
  }
  g_profileRoundTripNs +=
      (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - g_profileFrameOperationStart)
          .count();
  ++g_profileColorizeCalls;
  g_profileFrameOperationFinished = true;
}

static void EndProfileFrameOperation(void) {
  if (!g_profileDynamicHotPaths || g_profileFrameOperationDepth == 0) {
    return;
  }
  --g_profileFrameOperationDepth;
  if (g_profileFrameOperationDepth == 0) {
    g_profileFrameOperationFinished = false;
  }
}

static void InitCriticalTriggerLookupRuntimeState(void) {
  g_criticalTriggerMaskShapes.clear();
  if (g_serumData.criticalTriggerFramesBySignature.empty()) {
    return;
  }

  std::unordered_set<uint16_t> uniqueMaskShapeKeys;
  uniqueMaskShapeKeys.reserve(
      g_serumData.criticalTriggerFramesBySignature.size());
  for (const auto& entry : g_serumData.criticalTriggerFramesBySignature) {
    const uint8_t mask = static_cast<uint8_t>((entry.first >> 40) & 0xffu);
    const uint8_t shape = static_cast<uint8_t>((entry.first >> 32) & 0xffu);
    const uint16_t key = (uint16_t(mask) << 8) | shape;
    if (uniqueMaskShapeKeys.insert(key).second) {
      g_criticalTriggerMaskShapes.emplace_back(mask, shape);
    }
  }
}

static uint32_t IdentifyCriticalTriggerFrame(uint8_t* frame) {
  const auto profileStart = g_profileDynamicHotPaths
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
  if (!cromloaded || g_criticalTriggerMaskShapes.empty() ||
      g_serumData.criticalTriggerFramesBySignature.empty()) {
    if (g_profileDynamicHotPaths) {
      g_profileIdentifyCriticalNs +=
          (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - profileStart)
              .count();
      ++g_profileIdentifyCriticalCalls;
    }
    return IDENTIFY_NO_FRAME;
  }

  const uint32_t pixels = NativeFramePixels();
  for (const auto& maskShape : g_criticalTriggerMaskShapes) {
    const uint32_t hash =
        calc_crc32(frame, maskShape.first, pixels, maskShape.second);
    auto it = g_serumData.criticalTriggerFramesBySignature.find(
        MakeFrameSignature(maskShape.first, maskShape.second, hash));
    if (it != g_serumData.criticalTriggerFramesBySignature.end() &&
        !it->second.empty()) {
      if (g_profileDynamicHotPaths) {
        g_profileIdentifyCriticalNs +=
            (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - profileStart)
                .count();
        ++g_profileIdentifyCriticalCalls;
      }
      return it->second.front();
    }
  }

  if (g_profileDynamicHotPaths) {
    g_profileIdentifyCriticalNs +=
        (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - profileStart)
            .count();
    ++g_profileIdentifyCriticalCalls;
  }
  return IDENTIFY_NO_FRAME;
}

static uint32_t SelectFrameIdInWrapOrder(const std::vector<uint32_t>& frameIds,
                                         uint32_t startFrameId) {
  if (frameIds.empty() || g_serumData.nframes == 0) {
    return IDENTIFY_NO_FRAME;
  }

  uint32_t bestFrameId = frameIds.front();
  uint32_t bestDistance =
      (bestFrameId >= startFrameId)
          ? (bestFrameId - startFrameId)
          : (g_serumData.nframes - startFrameId + bestFrameId);
  for (size_t i = 1; i < frameIds.size(); ++i) {
    const uint32_t frameId = frameIds[i];
    const uint32_t distance =
        (frameId >= startFrameId)
            ? (frameId - startFrameId)
            : (g_serumData.nframes - startFrameId + frameId);
    if (distance < bestDistance) {
      bestDistance = distance;
      bestFrameId = frameId;
    }
  }
  return bestFrameId;
}

static uint32_t ResolveIdentifiedFrameMatch(uint8_t* frame, uint32_t inputCrc,
                                            uint32_t candidateFrameId,
                                            uint8_t mask, bool& first_match,
                                            uint32_t& lastfound_stream,
                                            uint32_t& lastframe_full_crc) {
  if (candidateFrameId >= g_serumData.nframes) {
    return IDENTIFY_NO_FRAME;
  }
  if (DebugIdentifyVerboseEnabled() &&
      DebugTraceMatches(inputCrc, candidateFrameId)) {
    Log("Serum debug identify candidate: inputCrc=%u frameId=%u "
        "mask=%u storedHash=%u lastfound=%u",
        inputCrc, candidateFrameId, mask,
        g_serumData.hashcodes[candidateFrameId][0], lastfound_stream);
  }
  if (first_match || candidateFrameId != lastfound_stream || mask < 255) {
    if (DebugIdentifyVerboseEnabled() &&
        DebugTraceMatches(inputCrc, candidateFrameId)) {
      Log("Serum debug identify decision: inputCrc=%u frameId=%u "
          "reason=%s firstMatch=%s lastfoundStream=%u mask=%u "
          "fullCrcBefore=%u",
          inputCrc, candidateFrameId,
          first_match ? "first-match"
                      : (candidateFrameId != lastfound_stream ? "new-frame-id"
                                                              : "mask-lt-255"),
          first_match ? "true" : "false", lastfound_stream, mask,
          lastframe_full_crc);
    }
    lastfound_stream = candidateFrameId;
    lastfound = candidateFrameId;
    lastframe_full_crc = crc32_fast(frame, NativeFramePixels());
    first_match = false;
    return candidateFrameId;
  }

  const uint32_t full_crc = crc32_fast(frame, NativeFramePixels());
  if (full_crc != lastframe_full_crc) {
    if (DebugIdentifyVerboseEnabled() &&
        DebugTraceMatches(inputCrc, candidateFrameId)) {
      Log("Serum debug identify decision: inputCrc=%u frameId=%u "
          "reason=full-crc-diff firstMatch=%s lastfoundStream=%u "
          "mask=%u fullCrcBefore=%u fullCrcNow=%u",
          inputCrc, candidateFrameId, first_match ? "true" : "false",
          lastfound_stream, mask, lastframe_full_crc, full_crc);
    }
    lastframe_full_crc = full_crc;
    lastfound = candidateFrameId;
    return candidateFrameId;
  }
  if (DebugIdentifyVerboseEnabled() &&
      DebugTraceMatches(inputCrc, candidateFrameId)) {
    Log("Serum debug identify decision: inputCrc=%u frameId=%u "
        "reason=same-frame firstMatch=%s lastfoundStream=%u mask=%u "
        "fullCrc=%u",
        inputCrc, candidateFrameId, first_match ? "true" : "false",
        lastfound_stream, mask, full_crc);
  }
  lastfound = candidateFrameId;
  return IDENTIFY_SAME_FRAME;
}

static bool IsCriticalMonochromeTriggerFrame(uint32_t frameId) {
  if (frameId >= g_serumData.nframes) {
    return false;
  }
  const uint32_t triggerId = g_serumData.SerumVersion == SERUM_V2
                                 ? g_serumData.monochromeTriggerIDs[frameId][0]
                                 : g_serumData.triggerIDs[frameId][0];
  return triggerId == MONOCHROME_TRIGGER_ID ||
         triggerId == MONOCHROME_PALETTE_TRIGGER_ID;
}
uint16_t monochromePaletteV2[16] = {0};
uint8_t monochromePaletteV2Length = 0;

uint32_t Serum_RenderScene(void);
static void BuildFrameLookupVectors(void);
static uint64_t MakeFrameSignature(uint8_t mask, uint8_t shape, uint32_t hash);
static uint64_t MakeSceneTripletKey(uint16_t sceneId, uint8_t group,
                                    uint16_t frameIndex);
static void InitFrameLookupRuntimeStateFromStoredData(void);
static void StopV2ColorRotations(void);
static bool CaptureMonochromePaletteFromFrameV2(uint32_t frameId);
static bool IsFullBlackFrame(const uint8_t* frame, uint32_t size);
static void ConfigureSceneEndHold(uint16_t sceneId, bool interruptable,
                                  uint8_t sceneOptions);
static void ForceNormalFrameRefreshAfterSceneEnd(void);
static bool StartScene(uint16_t sceneId, uint32_t now);
// Starts the scene that follows the one that has just finished, if any.
static bool StartFollowUpScene(uint32_t now);
static void ResetNotice(void);
// What the signature of the loaded cROMc says (see "Signed colorizations").
static serum_signing::CheckResult g_authenticity;
static void LogColorizationText(void);
// How much longer Serum_Load() takes for an unsigned cROMc of the current
// version (SERUM_UNSIGNED_LOAD_DELAY_MS, 30 s unless the build sets another),
// and how it waits; tests replace both.
#ifndef SERUM_UNSIGNED_LOAD_DELAY_MS
#define SERUM_UNSIGNED_LOAD_DELAY_MS 30000
#endif
static uint32_t g_unsignedLoadDelayMs = SERUM_UNSIGNED_LOAD_DELAY_MS;
static void WaitMs(uint32_t ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
static void (*g_unsignedLoadDelay)(uint32_t ms) = WaitMs;
static void LogAuthenticity(void);
static bool ValidateLoadedGeometry(bool isV2, const char* sourceTag);
uint32_t Identify_Frame(uint8_t* frame, bool sceneFrameRequested);

struct SceneResumeState {
  uint16_t nextFrame = 0;
  uint32_t timestampMs = 0;
  bool backward = false;
};
static std::unordered_map<uint32_t, SceneResumeState> g_sceneResumeState;
static constexpr uint32_t SCENE_RESUME_WINDOW_MS = 8000;

// variables
bool cromloaded = false;        // is there a crom loaded?
uint32_t lastfound = 0;         // last frame ID identified (current stream)
uint32_t lastfound_normal = 0;  // last frame ID for non-scene frames
uint32_t lastfound_scene = 0;   // last frame ID for scene frames
uint32_t lastframe_full_crc_normal = 0;
uint32_t lastframe_full_crc_scene = 0;
bool first_match_normal = true;
bool first_match_scene = true;
uint32_t firstUnknownFrameTimestamp = 0;
uint32_t lastTriggerID = 0xffffffff;  // last trigger ID found

// Speaker lights: the effects started since the last Serum_GetLightEffects()
// (bit n of lightPendingMask for channel n), and what each channel plays.
static uint32_t lightPendingMask = 0;
static Serum_Light_Effect lightPending[SERUM_LIGHT_CHANNELS];
struct LightChannelState {
  bool running = false;
  SerumLightAction action;
  uint32_t startMs = 0;
  uint32_t durationMs = 0;
};
static LightChannelState lightChannels[SERUM_LIGHT_CHANNELS];

static void ResetLights() {
  lightPendingMask = 0;
  for (LightChannelState& channel : lightChannels) channel = {};
}

// DOF events: those not fetched yet (Serum_GetDofEvents()), the turn-off
// values the frame shown last left for the next one, and that frame.
static std::deque<Serum_Dof_Event> dofPending;
static std::vector<SerumDofEvent> dofTurnOffs;
static uint32_t dofLastFrame = IDENTIFY_NO_FRAME;

static void ResetDof() {
  dofPending.clear();
  dofTurnOffs.clear();
  dofLastFrame = IDENTIFY_NO_FRAME;
}

static void QueueDofEvent(char type, int32_t number, int32_t value) {
  if (dofPending.size() >= SERUM_DOF_EVENTS_KEPT) return;
  Serum_Dof_Event event = {};
  event.type = type;
  event.number = number;
  event.value = value;
  dofPending.push_back(event);
}

// The DOF events of a frame being shown: first the turn-off values the frame
// before left, for the elements this frame does not set, then its own. The
// frame identified again (a comparison mask hides what changed) stays: it
// emits nothing.
static void QueueFrameDof(uint32_t frameId) {
  if (frameId == dofLastFrame) return;
  dofLastFrame = frameId;
  const SerumDofFrame* frame = g_serumData.DofFrame(frameId);
  for (const SerumDofEvent& off : dofTurnOffs) {
    const bool setHere = frame != nullptr &&
                         std::any_of(frame->events.begin(), frame->events.end(),
                                     [&off](const SerumDofEvent& event) {
                                       return event.type == off.type &&
                                              event.number == off.number;
                                     });
    if (!setHere) QueueDofEvent(off.type, off.number, off.offValue);
  }
  dofTurnOffs.clear();
  if (frame == nullptr) return;
  for (const SerumDofEvent& event : frame->events) {
    QueueDofEvent(event.type, event.number, event.value);
    if (event.hasOff) dofTurnOffs.push_back(event);
  }
}

// The light changes of a frame being shown. A channel already playing the
// same action is left alone (a frame shown again, or the frames of an
// animation that all start it), unless what it plays has run out.
static void QueueFrameLights(uint32_t frameId, uint32_t now) {
  if (!g_serumData.hasLights) return;
  const SerumLightFrame* frame = g_serumData.LightFrame(frameId);
  if (frame == nullptr) return;
  for (uint32_t channel = 0; channel < SERUM_LIGHT_CHANNELS; ++channel) {
    const SerumLightAction& action = frame->channels[channel];
    Serum_Light_Effect effect;
    if (!g_serumData.ResolveLightAction(action, effect)) continue;
    LightChannelState& state = lightChannels[channel];
    const bool expired =
        state.durationMs > 0 && now - state.startMs >= state.durationMs;
    if (state.running && !expired && state.action.kind == action.kind &&
        state.action.effect == action.effect &&
        state.action.color == action.color)
      continue;
    state.running = true;
    state.action = action;
    state.startMs = now;
    state.durationMs = effect.durationMs;
    lightPending[channel] = effect;
    lightPendingMask |= 1u << channel;
  }
}
uint32_t lasttriggerTimestamp = 0;
// The PUP trigger reported last (v2), with its own repeat timeout.
static uint32_t lastPupTriggerID = 0xffffffff;
static uint32_t lastPupTriggerTimestamp = 0;
bool isrotation = true;     // are there rotations to send
bool* framechecked = NULL;  // are these frames checked?
uint16_t ignoreUnknownFramesTimeout = 0;
uint8_t maxFramesToSkip = 0;
uint8_t framesSkippedCounter = 0;
uint8_t standardPalette[PALETTE_SIZE];
uint8_t standardPaletteLength = 0;
uint32_t colorshifts[MAX_COLOR_ROTATIONS];         // how many color we shifted
uint32_t colorshiftinittime[MAX_COLOR_ROTATIONS];  // when was the tick for this
uint32_t colorshifts32[MAX_COLOR_ROTATION_V2];  // how many color we shifted for
                                                // extra res
uint32_t colorshiftinittime32[MAX_COLOR_ROTATION_V2];  // when was the tick for
                                                       // this for extra res
uint32_t colorshifts64[MAX_COLOR_ROTATION_V2];  // how many color we shifted for
                                                // extra res
uint32_t colorshiftinittime64[MAX_COLOR_ROTATION_V2];  // when was the tick for
                                                       // this for extra res
uint32_t colorrotseruminit;  // initial time when all the rotations started
uint32_t
    colorrotnexttime[MAX_COLOR_ROTATIONS];  // next time of the next rotation
uint32_t colorrotnexttime32[MAX_COLOR_ROTATION_V2];  // next time of the next
                                                     // rotation
uint32_t colorrotnexttime64[MAX_COLOR_ROTATION_V2];  // next time of the next
                                                     // rotation
// rotation
bool enabled = true;  // is colorization enabled?

bool isoriginalrequested =
    true;  // are the original resolution frames requested by the caller
bool isextrarequested =
    false;  // are the extra resolution frames requested by the caller
bool isoriginalfallbackrequested =
    false;  // should original resolution be rendered only as fallback when the
            // preferred extra resolution is unavailable

uint8_t runtimeScalingAlgorithm =
    SERUM_SCALING_SCALE2X;  // cached from g_serumData.scalingAlgorithm
                            // at load time

// The upscaling algorithm this colorization selected, as libframeutil's enum.
static inline FrameUtil::ScalingAlgorithm RuntimeScalingAlgorithm() {
  // A real machine, scales force line doubling for memory savings and
  // performance.
  if (is_real_machine()) return FrameUtil::ScalingAlgorithm::LineDoubling;
  // Everything that is not line doubling is Scale2x, and libserum's Scale2x is
  // libframeutil's Scale2xPreserve. Reference Scale2x is still there and is
  // still what a host with no ROM frame has to use, but no colorization
  // selects it any more.
  switch (runtimeScalingAlgorithm) {
    case SERUM_SCALING_LINE_DOUBLING:
      return FrameUtil::ScalingAlgorithm::LineDoubling;
    default:
      return FrameUtil::ScalingAlgorithm::Scale2xPreserve;
  }
}

static inline const char* ScalingAlgorithmNameOf(uint8_t algorithm) {
  return algorithm == SERUM_SCALING_LINE_DOUBLING ? "line-doubling" : "scale2x";
}

static inline const char* ScalingAlgorithmName() {
  return ScalingAlgorithmNameOf(runtimeScalingAlgorithm);
}

bool upscaleExtraFromOriginal =
    false;  // 32p content with a 64p request: libserum owns the upscale
bool originalPlaneRequestedByCaller =
    false;  // did the caller actually ask for the 32p plane
// CRC of the 32p plane the extra plane was last derived from, and whether the
// extra plane still holds that derivation.
//
// A stream of slightly different ROM frames can colorize to one identical 32p
// picture -- that is what a colorization is for. The upscale does not read only
// that picture though: the preserving corner test and the separator search both
// consult the ROM frame, so the same 32p plane upscales differently as the ROM
// frame underneath it jitters, and a static colorized frame acquires a moving
// extra plane. Deriving it again from a picture that has not changed can only
// produce what is already there, or something worse.
//
// Compared by CRC of the finished 32p plane rather than by frame id: the same
// static picture is reached from different frames, and it is the picture that
// decides whether the extra plane is still right.
uint32_t lastUpscaledSdCrc = 0;
bool lastUpscaledSdValid = false;
// The picture and the rotation tables last reported to the caller as a new
// frame.
//
// A colorization exists to turn many slightly different ROM frames into one
// stable picture, and it routinely does so through different frame ids: the
// same score screen is matched by a dozen frames that differ only where the
// colorization paints the same colour anyway. Every one of them is currently
// reported as a new frame, so the host re-renders it and sends it to the
// display, and anything keyed on a frame arriving starts over.
//
// Compared after the frame is finished -- statics, dynamics, sprites and all
// -- because that is the only point at which "the caller would see the same
// thing" is knowable.
uint32_t lastReportedOutputCrc = 0;
uint32_t lastReportedRotationCrc = 0;
bool lastReportedOutputValid = false;
// How often a finished frame turned out to be the picture already on display.
// Reported by the layer debug log.
uint32_t sameOutputReportCount = 0;
// How often the extra plane was kept rather than derived again. Reported by
// the layer debug log, so a "the 64p frame is stuck" report can be read
// against it.
uint32_t extraPlaneReuseCount = 0;

bool extraPlaneIsDerived =
    false;  // frame64 currently holds an upscale of frame32 rather than
            // natively rendered extra-resolution content

// Coverage mask for the scaled layer: one byte per ORIGINAL-resolution pixel,
// non-zero where the scaled layer owns the pixel and must paint over whatever
// the natively rendered HD layer put there. This is the artifact that lets one
// upscale pass composite correctly over HD statics: the mask decides what the
// layer CONTRIBUTES, while frame32 -- a complete picture -- decides how the
// upscaler rounds. Those are deliberately two different questions.
uint8_t* scaledLayerCoverage = NULL;

// The frame's own scaled-layer coverage, snapshotted before any sprite renders.
//
// Each sprite scopes the mask to itself so its composite cannot re-paint an
// earlier sprite's pixels over later HD art. Zeroing the mask for that is too
// blunt: it also drops what the FRAME owns there, and the sprite's composite
// then leaves those pixels holding the pre-sprite upscale. They are stale,
// because drawing the sprite changes which source Scale2x picks for the
// destinations around it, not only for the ones the sprite covers. Restoring
// the frame's coverage instead of clearing it keeps every pixel the SD layer
// owns in the recomposite, while still excluding other sprites.
uint8_t* frameLayerCoverage = NULL;

// Thousands separators found in the 32p plane, and a copy of that plane with
// them removed.
//
// Scale2x connects diagonally adjacent pixels of the same colour -- that is the
// whole algorithm, not a flaw in it. A score's separator sits diagonally below
// the digit before it, so the upscale bridges the two and the comma runs into
// the number. Nothing local can distinguish that from a diagonal stroke inside
// a glyph, which is the same pattern; the difference is what the pixels MEAN.
//
// So the separator is taken out of the picture before the upscale, scaled on
// its own, and put back. Digits then scale with no separator adjacent to bridge
// to, and the separator keeps its exact shape.
uint8_t* separatorMask = NULL;
uint16_t* separatorFreeFrame = NULL;
// The separators alone, everything else zero, for scaling them by themselves.
uint16_t* separatorOnlyFrame = NULL;
// Where the marked pixels are. A frame has a handful, and the stamp-back would
// otherwise scan the whole plane three times looking for them -- once per
// upscale, and sprites upscale again per sprite.
static const uint32_t kSeparatorMaxPixels = 256;
uint32_t separatorPixels[kSeparatorMaxPixels];
uint32_t separatorPixelCount = 0;
// Scratch for DetectSeparators(), allocated once. It runs on every upscale
// call -- once per frame plus once per sprite -- so per-call heap traffic here
// would be paid dozens of times a frame on the Pi.
uint32_t* separatorRowCount = NULL;
uint8_t* separatorDescends = NULL;
// Pixels a bottom line must carry before it can hold a separator. Dithered
// artwork carries one to five pixels of a shade per row, and at that size the
// comparison of two rows is decided by noise. Real text clears this: the score
// on spagb_100 frame 241 has 23.
static const uint32_t kSeparatorMinBaseline = 8;
// The least height of a glyph, in rows. The smallest score fonts have five;
// what is flatter is a separator, a full stop or dithered artwork.
static const uint32_t kSeparatorMinGlyphHeight = 4;
// Blank columns that may lie between two glyphs of one line, as a multiple of
// their height. Room for a glyph and a separator: a score stays one line when
// something drawn across it, in the same shade, covers a digit.
static const uint32_t kSeparatorGapMultiple = 2;
// A number with a separator has four digits or more. Two of them may touch.
static const uint32_t kSeparatorMinGlyphs = 3;
// A separator is a handful of pixels; anything that grows past this is not
// one, and only its descending columns are taken.
static const uint32_t kSeparatorMaxComponent = 12;
// A separator kept from an earlier frame.
//
// Several Stern games wipe a score away one row at a time from the top instead
// of blinking it. Two rows in and the number is too short for the analysis
// above to work: the bottom line no longer stands out from the rows over it,
// the run reads as one squat band, and the commas stop being recognized --
// so, three frames into the animation, they fuse with what is left of the
// digits in the upscale, which is precisely when the remaining fragments are
// most confusable.
//
// Nothing about the comma itself changed though. So a separator, once found,
// is carried while the picture immediately around it is untouched: its own
// pixels and a one-row, two-column margin. The wipe never reaches that margin
// until it reaches the comma, at which point the memory is dropped and the
// frame is judged on its own again. A digit growing into the comma changes the
// margin too, which is the other thing that has to end it.
//
// Kept per separator rather than per zone so that one part of a zone changing
// does not throw away the decisions made in the rest of it.
static const uint32_t kSeparatorMaxRemembered = 32;
static const uint32_t kSeparatorWindowMax = 64;
struct RememberedSeparator {
  uint32_t px[kSeparatorMaxComponent];
  uint16_t win[kSeparatorWindowMax];
  uint16_t x0, y0, x1, y1;
  uint8_t n;
  uint8_t wn;
};
RememberedSeparator rememberedSeparators[kSeparatorMaxRemembered];
uint32_t rememberedSeparatorCount = 0;

// A connected piece of one shade: a glyph, a separator, several of them where
// they touch, or anything else in the dynamic content.
struct SeparatorShape {
  uint32_t n;       // pixels
  uint32_t parent;  // union-find, first for the pixels and then for the line
  uint32_t next;    // the next shape that starts in the same column
  uint32_t inLine;  // the next shape of the same line
  uint32_t line;    // the line it was last judged in
  uint16_t shade;
  uint16_t x0, y0, x1, y1;
};
// Shapes are numbered from 1; 0 is a pixel without text.
SeparatorShape* separatorShapes = NULL;
uint32_t* separatorShapeOf = NULL;     // the shape of each pixel
uint32_t* separatorShapeStart = NULL;  // the first shape of each column
uint16_t* separatorTextFrame = NULL;   // the 32p plane, lit dynamic pixels only
// The ROM frame currently being colorized, or NULL outside a colorize call.
//
// Scale2xPreserve needs it. Its rule is that a pixel the source lit must not be
// rounded away, but it is implemented in libframeutil against the output
// colour, where "not lit" can only mean colour zero. A colorization whose
// background is not black therefore loses the protection completely: on
// afm_113b the "BALL"/"CREDITS" caption sits on dark blue, and every eaten
// pixel was a ROM shade 3 replaced by a neighbouring shade 0 -- lit source,
// unlit neighbour, exactly what the rule exists to prevent. The ROM frame is
// the only place that distinction survives colorization.
const uint8_t* romFrameForUpscale = NULL;
// A background with the game's frame in front of it -- the frame's background
// image or a background scene: the picture the upscale reads is put together
// from two sources, and the game's content has to scale as if it were drawn on
// black and then put on the background. Scale2x rounds a corner only where the
// two pixels beside it match, and a background with texture almost never
// matches itself: in front of an image the text came out nearly line doubled,
// and in front of a movie, whose colours change with every step, it flickered.
// So where the background shows, the game's content is scaled as on black:
// upscaleBackgroundMask marks those pixels, the selection for a pixel of the
// game's content sees them as black, and upscaleRomReference -- the game
// frame's shades, unlit where the background shows -- is what the corner rule
// and the separator filter read (through UpscaleRomFrame()). Reading the ROM
// frame of the call instead judged the text on the scene's marker frame in
// every scene step. Both hold for the rest of the colorize call that built
// them (sprites included); a sprite pixel drawn over the background takes its
// pixel out of the mask.
uint8_t upscaleRomReference[256 * 64] = {0};
uint8_t upscaleBackgroundMask[256 * 64] = {0};
const uint8_t* upscaleRomOverride = NULL;
// The selection source in front of a background, as a key: 0 where the
// background shows, the colour plus one everywhere else.
//
// "On black" means on nothing. libframeutil compares the selection source and
// counts outside the frame as T(), so the background has to be 0 to match the
// outside, and black content must not be 0: with colours as keys, a black
// outline or a black glyph matched the background and was scaled as if it were
// not there.
uint32_t upscaleBackgroundFreeFrame[256 * 64] = {0};
// Inner corners the scaled layer fills on the background, over HD content.
//
// Scaled on black, the content fills the inner corners of its diagonals: the
// destination pixel beside a step takes the content's colour. That pixel's own
// source is the background, which the layer does not own where HD content
// stands, so it was left to the HD plane and every diagonal kept its steps.
// The layer now paints those pixels too, and remembers what the HD plane held
// there: a sprite composites its region again after the frame, and where the
// picture the sprite left no longer fills a corner, the HD plane's pixel comes
// back instead of the frame's fill. One entry per extra-plane pixel; the
// rotation entries are two per pixel, as in rotationsinframe64.
uint8_t* upscaleFillMarked = NULL;
uint16_t* upscaleFillColour = NULL;
uint16_t* upscaleFillUnderlay = NULL;
uint16_t* upscaleFillUnderlayRotation = NULL;

// The ROM frame the upscale judges pixels on; NULL outside a colorize call.
static inline const uint8_t* UpscaleRomFrame(void) {
  return upscaleRomOverride ? upscaleRomOverride : romFrameForUpscale;
}
// Source index per destination pixel, for the whole-frame upscale.
//
// The composite below needs the index Scale2x selected, not just the colour:
// it consults the coverage mask with it and carries the dyna-layer map through
// with it. Asking for that one destination pixel at a time meant 16384 calls
// for a 128x32 frame, each re-deriving the same neighbourhood -- 23.9 us
// against 6.2 us for the whole plane in one pass on a Cortex-A53.
uint32_t* upscaleIndexPlane = NULL;
// The same for the selection on upscaleBackgroundFreeFrame, which the game's
// content in front of a background selects on.
uint32_t* upscaleBackgroundFreeIndexPlane = NULL;
// The mask is a property of the composited 32p plane, so it is computed once
// per frame rather than on every upscale. Sprite compositing calls the upscale
// again per sprite to preserve z-order, and re-deriving the whole-frame mask
// each time cost 7.6 us a go -- more than the upscale it was serving.
bool separatorMaskValid = false;
uint32_t separatorMaskCount = 0;

bool scaledLayerHasCoverage = false;  // any pixel owned on the current frame

// Per-pixel dyna layer of LIT dynamic content, "layer + 1" (0 = not lit
// dynamic). Kept at both resolutions: the SD one is filled while rendering, the
// HD one is carried through the composite's source selection. The HD copy is
// what lets dynamic shadows be generated from the UPSCALED glyph rather than
// from the SD glyph -- see GenerateExtraPlaneShadows().
uint8_t* sdDynaLayerMap = NULL;
// Dynamic shadows at original resolution, recorded but not yet painted.
//
// The extra plane regenerates shadows from the UPSCALED glyph, so the picture
// the upscale reads must not contain the original-resolution ones: a shadow
// pixel there is one source pixel, which is two extra-plane pixels, and the
// regenerated shadow under the default native offset is one. The other one
// belongs to the background -- and the only way to know what the background
// was is to never have drawn over it. Painting them and marking them unowned
// was worse still: the composite then skipped their whole 2x2 block and
// nothing wrote it at all, so those pixels kept the previous frame.
//
// So they are recorded here while the original plane is rendered, and replayed
// into it after the upscale, and only for a caller that asked for the 32p
// plane at all.
uint16_t* sdShadowColour = NULL;
uint8_t* sdShadowClaim = NULL;
// Most frames record nothing; skip the replay scan for them.
bool sdShadowClaimAny = false;
uint8_t* hdDynaLayerMap = NULL;
uint8_t shadowOffsetModeRuntime = SERUM_SHADOW_OFFSET_NATIVE;
// Width the 64p output plane was allocated for, in pixels.
//
// mySerum.width64 is an OUTPUT field: Colorize_Framev2() clears it at the start
// of every frame and each render path sets it to what it produced. It therefore
// says nothing about how much room frame64 has, and must not be used as a
// precondition for writing into it.
uint32_t allocatedPlaneWidth64 = 0;

uint32_t masterPlaneWidth32 =
    0;  // width of the 32p master plane, even while unadvertised

// The public C constants, the persisted cROMc header value and the shared
// libframeutil selector are the same numbering, so a host can pass what
// Serum_GetScalingAlgorithm() returns straight to libframeutil and scale the
// way libserum did. Keep them locked together.
//
// SERUM_SCALING_SCALE2X is libframeutil's Scale2xPreserve. Reference Scale2x
// remains in libframeutil -- a host scaling a finished frame has no ROM frame
// to judge a corner against, so it is what that host has to use -- but libserum
// does not offer it.
static_assert(SERUM_SCALING_LINE_DOUBLING ==
                  static_cast<int>(FrameUtil::ScalingAlgorithm::LineDoubling),
              "SERUM_SCALING_LINE_DOUBLING must match FrameUtil");
static_assert(
    SERUM_SCALING_SCALE2X ==
        static_cast<int>(FrameUtil::ScalingAlgorithm::Scale2xPreserve),
    "SERUM_SCALING_SCALE2X must match FrameUtil's Scale2xPreserve");

uint32_t
    rotationnextabsolutetime[MAX_COLOR_ROTATIONS];  // cumulative time for the
                                                    // next rotation for each
                                                    // color rotation

Serum_Frame_Struc mySerum;  // structure to keep communicate colorization data

uint8_t* frameshape = NULL;  // memory for shape mode conversion of ythe frame

static uint32_t GetEnvUint32Auto(const char* name, uint32_t defaultValue) {
  const char* value = std::getenv(name);
  if (!value || value[0] == '\0') {
    return defaultValue;
  }
  char* endPtr = nullptr;
  unsigned long parsed = std::strtoul(value, &endPtr, 0);
  if (endPtr == value || *endPtr != '\0') {
    return defaultValue;
  }
  return static_cast<uint32_t>(parsed);
}

static uint64_t GetProcessResidentMemoryBytes() {
#if defined(__APPLE__)
  mach_task_basic_info info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
    return static_cast<uint64_t>(info.resident_size);
  }
#elif defined(__unix__)
  long rssPages = 0;
  FILE* statm = std::fopen("/proc/self/statm", "r");
  if (statm != nullptr) {
    if (std::fscanf(statm, "%*s %ld", &rssPages) == 1 && rssPages > 0) {
      std::fclose(statm);
      const long pageSize = sysconf(_SC_PAGESIZE);
      if (pageSize > 0) {
        return static_cast<uint64_t>(rssPages) *
               static_cast<uint64_t>(pageSize);
      }
    } else {
      std::fclose(statm);
    }
  }
#endif

#if defined(__unix__) || defined(__APPLE__)
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage) == 0) {
#if defined(__APPLE__)
    return static_cast<uint64_t>(usage.ru_maxrss);
#else
    return static_cast<uint64_t>(usage.ru_maxrss) * 1024ull;
#endif
  }
#endif

  return 0;
}

static void ResetStartupRssProfile() {
  if (!g_profileDynamicHotPaths) {
    g_profileStartupStartRssBytes = 0;
    g_profileStartupPeakRssBytes = 0;
    g_profileStartupPeakStage = "startup-begin";
    return;
  }
  g_profileStartupStartRssBytes = GetProcessResidentMemoryBytes();
  g_profileStartupPeakRssBytes = g_profileStartupStartRssBytes;
  g_profileStartupPeakStage = "startup-begin";
}

static void NoteStartupRssSample(const char* stage) {
  if (!g_profileDynamicHotPaths) {
    return;
  }
  const uint64_t rssBytes = GetProcessResidentMemoryBytes();
  if (rssBytes >= g_profileStartupPeakRssBytes) {
    g_profileStartupPeakRssBytes = rssBytes;
    g_profileStartupPeakStage = stage;
  }
}

static void LogStartupRssSummary() {
  if (!g_profileDynamicHotPaths) {
    return;
  }
  const uint64_t currentBytes = GetProcessResidentMemoryBytes();
  const double startMiB =
      (double)g_profileStartupStartRssBytes / (1024.0 * 1024.0);
  const double currentMiB = (double)currentBytes / (1024.0 * 1024.0);
  const double peakMiB =
      (double)g_profileStartupPeakRssBytes / (1024.0 * 1024.0);
  Log("Perf startup peak: start=%.1fMiB current=%.1fMiB peak=%.1fMiB stage=%s",
      startMiB, currentMiB, peakMiB, g_profileStartupPeakStage);
}

static void ResetDynamicHotPathProfile() {
  g_profileRoundTripNs = 0;
  g_profileColorizeFrameV2Ns = 0;
  g_profileColorizeSpriteV2Ns = 0;
  g_profileCheckSpritesV2Ns = 0;
  g_profileColorizeCalls = 0;
  g_profileIdentifyTotalNs = 0;
  g_profileIdentifyNormalNs = 0;
  g_profileIdentifySceneNs = 0;
  g_profileIdentifyCriticalNs = 0;
  g_profileIdentifyNormalCalls = 0;
  g_profileIdentifySceneCalls = 0;
  g_profileIdentifyCriticalCalls = 0;
  g_profileIncomingFrameCalls = 0;
  g_profileNoFrameReturns = 0;
  g_profileSameFrameReturns = 0;
  g_profileLastLoggedInputCount = 0;
  g_profilePeakRssBytes = GetProcessResidentMemoryBytes();
  g_profileFrameOperationDepth = 0;
  g_profileFrameOperationFinished = false;
}

static void MaybeLogDynamicHotPathProfileWindow(bool sceneFrameRequested) {
  if (!g_profileDynamicHotPaths || sceneFrameRequested ||
      g_profileIncomingFrameCalls == 0 ||
      (g_profileIncomingFrameCalls % 240u) != 0u ||
      g_profileIncomingFrameCalls == g_profileLastLoggedInputCount) {
    return;
  }

  const double roundTripMs = g_profileColorizeCalls == 0
                                 ? 0.0
                                 : (double)g_profileRoundTripNs /
                                       (double)g_profileColorizeCalls /
                                       1000000.0;
  const double frameMs = g_profileColorizeCalls == 0
                             ? 0.0
                             : (double)g_profileColorizeFrameV2Ns /
                                   (double)g_profileColorizeCalls / 1000000.0;
  const double spriteMs = g_profileColorizeCalls == 0
                              ? 0.0
                              : (double)g_profileColorizeSpriteV2Ns /
                                    (double)g_profileColorizeCalls / 1000000.0;
  const double spriteCheckMs = g_profileColorizeCalls == 0
                                   ? 0.0
                                   : (double)g_profileCheckSpritesV2Ns /
                                         (double)g_profileColorizeCalls /
                                         1000000.0;
  const double identifyMs = g_profileColorizeCalls == 0
                                ? 0.0
                                : (double)g_profileIdentifyTotalNs /
                                      (double)g_profileColorizeCalls /
                                      1000000.0;
  const double identifyNormalMs =
      g_profileIdentifyNormalCalls == 0
          ? 0.0
          : (double)g_profileIdentifyNormalNs /
                (double)g_profileIdentifyNormalCalls / 1000000.0;
  const double identifySceneMs = g_profileIdentifySceneCalls == 0
                                     ? 0.0
                                     : (double)g_profileIdentifySceneNs /
                                           (double)g_profileIdentifySceneCalls /
                                           1000000.0;
  const double identifyCriticalMs =
      g_profileIdentifyCriticalCalls == 0
          ? 0.0
          : (double)g_profileIdentifyCriticalNs /
                (double)g_profileIdentifyCriticalCalls / 1000000.0;
  const uint64_t rssBytes = GetProcessResidentMemoryBytes();
  if (rssBytes > g_profilePeakRssBytes) {
    g_profilePeakRssBytes = rssBytes;
  }
  const double rssMiB = (double)rssBytes / (1024.0 * 1024.0);
  const double peakRssMiB = (double)g_profilePeakRssBytes / (1024.0 * 1024.0);
  Log("Perf dynamic avg: frame=%.3fms Colorize_Framev2=%.3fms "
      "Colorize_Spritev2=%.3fms Check_Spritesv2=%.3fms Identify=%.3fms "
      "IdentifyNormal=%.3fms IdentifyScene=%.3fms "
      "IdentifyCritical=%.3fms inputs=%llu rendered=%llu "
      "same=%llu noFrame=%llu rss=%.1fMiB peak=%.1fMiB",
      roundTripMs, frameMs, spriteMs, spriteCheckMs, identifyMs,
      identifyNormalMs, identifySceneMs, identifyCriticalMs,
      static_cast<unsigned long long>(g_profileIncomingFrameCalls),
      static_cast<unsigned long long>(g_profileColorizeCalls),
      static_cast<unsigned long long>(g_profileSameFrameReturns),
      static_cast<unsigned long long>(g_profileNoFrameReturns), rssMiB,
      peakRssMiB);
  if (g_profileSparseVectors) {
    g_serumData.LogSparseVectorProfileSnapshot();
  }
  g_profileLastLoggedInputCount = g_profileIncomingFrameCalls;
  if (g_profileDynamicHotPathsWindowed) {
    ResetDynamicHotPathProfile();
  }
}

static void InitDebugFrameTracingFromEnv(void) {
  if (g_debugFrameTracingInitialized) {
    return;
  }
  g_debugFrameTracingInitialized = true;
  g_debugTargetInputCrc = GetEnvUint32Auto("SERUM_DEBUG_INPUT_CRC", 0);
  g_debugTargetFrameId = GetEnvUint32Auto("SERUM_DEBUG_FRAME_ID", 0xffffffffu);
  g_debugStageHashes = IsEnvFlagEnabled("SERUM_DEBUG_STAGE_HASHES");
  g_debugTraceAllInputs = IsEnvFlagEnabled("SERUM_DEBUG_TRACE_INPUTS");
  g_debugBypassSceneGate = IsEnvFlagEnabled("SERUM_DEBUG_BYPASS_SCENE_GATE");
  g_debugVerboseIdentify = IsEnvFlagEnabled("SERUM_DEBUG_IDENTIFY_VERBOSE");
  g_debugVerboseSprites = IsEnvFlagEnabled("SERUM_DEBUG_SPRITE_VERBOSE");
  g_debugVerboseScenes = IsEnvFlagEnabled("SERUM_DEBUG_SCENE_VERBOSE");
  g_debugAnyTracing =
      g_debugTargetInputCrc != 0 || g_debugTargetFrameId != 0xffffffffu ||
      g_debugStageHashes || g_debugTraceAllInputs || g_debugBypassSceneGate ||
      g_debugVerboseIdentify || g_debugVerboseSprites || g_debugVerboseScenes;
  if (g_debugAnyTracing) {
    Log("Serum debug tracing enabled: inputCrc=%u frameId=%u stageHashes=%s "
        "traceAllInputs=%s bypassSceneGate=%s identifyVerbose=%s "
        "spriteVerbose=%s sceneVerbose=%s",
        g_debugTargetInputCrc, g_debugTargetFrameId,
        g_debugStageHashes ? "on" : "off", g_debugTraceAllInputs ? "on" : "off",
        g_debugBypassSceneGate ? "on" : "off",
        g_debugVerboseIdentify ? "on" : "off",
        g_debugVerboseSprites ? "on" : "off",
        g_debugVerboseScenes ? "on" : "off");
  }
}

// Did the caller actually ask to trace anything?
//
// DebugTraceMatches() is a FILTER, not a switch: with no target set it matches
// every frame, so that a verbose flag shows everything until the user narrows
// it to one frame id or one input CRC. A log site that has no verbose flag of
// its own must therefore ask this as well, or it writes a line for every frame
// of every game -- which is how the layer trace came to flood a host's INFO
// log.
static bool DebugFrameTracingRequested() {
  InitDebugFrameTracingFromEnv();
  return g_debugTargetInputCrc != 0 || g_debugTargetFrameId != 0xffffffffu;
}

// The CRC of the incoming ROM frame exists to be quoted in debug logs and to
// filter them (SERUM_DEBUG_INPUT_CRC). It is only computed when some debug
// switch is on; without one it reads as 0 and nothing looks at it.
static bool DebugInputCrcWanted() {
  InitDebugFrameTracingFromEnv();
  return g_debugAnyTracing;
}

static bool DebugTraceMatches(uint32_t inputCrc, uint32_t frameId) {
  InitDebugFrameTracingFromEnv();
  const bool crcMatches =
      (g_debugTargetInputCrc == 0) || (inputCrc == g_debugTargetInputCrc);
  const bool frameMatches = (g_debugTargetFrameId == 0xffffffffu) ||
                            (frameId == g_debugTargetFrameId);
  return crcMatches && frameMatches;
}

static bool DebugTraceMatchesInputCrc(uint32_t inputCrc) {
  InitDebugFrameTracingFromEnv();
  return (g_debugTargetInputCrc == 0) || (inputCrc == g_debugTargetInputCrc);
}

static bool DebugTraceAllInputsEnabled() {
  InitDebugFrameTracingFromEnv();
  return g_debugTraceAllInputs;
}

static bool DebugIdentifyVerboseEnabled() {
  InitDebugFrameTracingFromEnv();
  return g_debugVerboseIdentify;
}

static bool DebugSpriteVerboseEnabled() {
  InitDebugFrameTracingFromEnv();
  return g_debugVerboseSprites;
}

static bool DebugSceneVerboseEnabled() {
  InitDebugFrameTracingFromEnv();
  return g_debugVerboseScenes;
}

static double DurationMs(std::chrono::steady_clock::time_point start,
                         std::chrono::steady_clock::time_point end) {
  return (double)std::chrono::duration_cast<std::chrono::microseconds>(end -
                                                                       start)
             .count() /
         1000.0;
}

static void DebugLogSceneEvent(const char* event, uint16_t sceneId,
                               uint16_t frameIndex, uint16_t frameCount,
                               uint16_t durationPerFrame, uint8_t options,
                               bool interruptable, bool startImmediately,
                               uint8_t repeatCount, uint8_t group = 0,
                               int result = -1) {
  if (!DebugSceneVerboseEnabled()) {
    return;
  }
  Log("Serum debug scene event: event=%s sceneId=%u frameIndex=%u "
      "frameCount=%u duration=%u options=%u interruptable=%s "
      "startImmediately=%s repeat=%u group=%u result=%d",
      event ? event : "unknown", sceneId, frameIndex, frameCount,
      durationPerFrame, options, interruptable ? "true" : "false",
      startImmediately ? "true" : "false", repeatCount, group, result);
}

static void DebugLogFrameMetadataIfRequested(uint32_t frameId) {
  InitDebugFrameTracingFromEnv();
  if (g_debugTargetFrameId == 0xffffffffu || frameId != g_debugTargetFrameId ||
      frameId >= g_serumData.nframes || g_debugFrameMetaLoggedFor == frameId) {
    return;
  }
  g_debugFrameMetaLoggedFor = frameId;

  const uint8_t mask = g_serumData.compmaskID[frameId][0];
  const uint8_t shape = g_serumData.shapecompmode[frameId][0];
  const uint32_t hash = g_serumData.hashcodes[frameId][0];
  const uint8_t active = g_serumData.activeframes[frameId][0];
  const uint32_t triggerId = g_serumData.triggerIDs[frameId][0];
  const uint16_t backgroundId = g_serumData.backgroundIDs[frameId][0];
  const uint8_t isExtra = g_serumData.isextraframe[frameId][0];
  const uint8_t hasDynamic = (frameId < g_serumData.frameHasDynamic.size())
                                 ? g_serumData.frameHasDynamic[frameId]
                                 : 0;
  const uint8_t hasDynamicExtra =
      (frameId < g_serumData.frameHasDynamicExtra.size())
          ? g_serumData.frameHasDynamicExtra[frameId]
          : 0;
  const uint8_t isScene = (frameId < g_serumData.frameIsScene.size())
                              ? g_serumData.frameIsScene[frameId]
                              : 0;

  Log("Serum debug frame meta: frameId=%u mask=%u shape=%u hash=%u active=%u "
      "triggerId=%u backgroundId=%u isExtra=%u hasDynamic=%u "
      "hasDynamicExtra=%u isScene=%u",
      frameId, mask, shape, hash, active, triggerId, backgroundId, isExtra,
      hasDynamic, hasDynamicExtra, isScene);

  const uint16_t* spriteSlots = g_serumData.framesprites[frameId];
  const uint16_t* spriteBB = g_serumData.framespriteBB[frameId];
  uint32_t spriteCount = 0;
  const uint32_t slots = g_serumData.SpritesPerFrame();
  for (uint32_t i = 0; i < slots; ++i) {
    if (spriteSlots[i] == SERUM_NO_SPRITE) {
      break;
    }
    ++spriteCount;
  }
  if (spriteCount == 0) {
    Log("Serum debug frame sprites: frameId=%u count=0", frameId);
    return;
  }

  for (uint32_t i = 0; i < spriteCount; ++i) {
    const uint16_t spriteId = spriteSlots[i];
    const uint8_t usesShape = (spriteId < g_serumData.spriteUsesShape.size())
                                  ? g_serumData.spriteUsesShape[spriteId]
                                  : g_serumData.sprshapemode[spriteId][0];
    Log("Serum debug frame sprite-slot: frameId=%u slot=%u spriteId=%u "
        "bbox=[%u,%u..%u,%u] usesShape=%u",
        frameId, i, spriteId, spriteBB[i * 4], spriteBB[i * 4 + 1],
        spriteBB[i * 4 + 2], spriteBB[i * 4 + 3], usesShape);
  }

  g_serumData.DebugLogPackingSidecarsStorageSizes();
}

static bool FrameHasRenderableContent(uint32_t frameId) {
  if (frameId >= g_serumData.nframes) {
    return false;
  }
  if (g_serumData.activeframes[frameId][0] != 0) {
    return true;
  }
  if (g_serumData.backgroundIDs[frameId][0] < g_serumData.nbackgrounds) {
    return true;
  }
  if (frameId < g_serumData.frameHasDynamic.size() &&
      g_serumData.frameHasDynamic[frameId] > 0) {
    return true;
  }
  if (frameId < g_serumData.frameHasDynamicExtra.size() &&
      g_serumData.frameHasDynamicExtra[frameId] > 0) {
    return true;
  }
  return false;
}

static uint64_t DebugHashBytesFNV1a64(const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  uint64_t hash = 1469598103934665603ULL;
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ULL;
  }
  return hash;
}

static uint64_t DebugHashCurrentOutputFrame(uint32_t frameId, bool isExtra) {
  uint16_t* output = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  if ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.frame32) {
    output = mySerum.frame32;
    width = mySerum.width32;
    height = 32;
  } else if ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) && mySerum.frame64) {
    output = mySerum.frame64;
    width = mySerum.width64;
    height = 64;
  }
  if (!output || width == 0 || height == 0) {
    return 0;
  }
  // The hash is for the log line below and nothing else.
  InitDebugFrameTracingFromEnv();
  if (!g_debugStageHashes ||
      !DebugTraceMatches(g_debugCurrentInputCrc, frameId)) {
    return 0;
  }
  const uint64_t hash = DebugHashBytesFNV1a64(
      output, static_cast<size_t>(width) * height * sizeof(uint16_t));
  Log("Serum debug stage hash: frameId=%u inputCrc=%u stage=%s hash=%llu "
      "size=%ux%u",
      frameId, g_debugCurrentInputCrc, isExtra ? "base-extra" : "base",
      static_cast<unsigned long long>(hash), width, height);
  return hash;
}

static void DebugLogColorizeFrameV2Assets(
    uint32_t frameId, uint32_t inputCrc, bool isExtra, uint32_t width,
    uint32_t height, const uint16_t* frameColors,
    const uint8_t* frameBackgroundMask, const uint16_t* frameBackground,
    bool frameHasDynamic, const uint8_t* frameDyna,
    const uint8_t* frameDynaActive, const uint16_t* frameDynaColors,
    const uint16_t* colorRotations, uint16_t backgroundId) {
  if (!g_debugStageHashes || !DebugTraceMatches(inputCrc, frameId)) {
    return;
  }

  const uint32_t pixelCount = width * height;
  uint32_t backgroundMaskPixels = 0;
  uint32_t dynamicActivePixels = 0;
  uint32_t dynamicNonZeroPixels = 0;
  if (frameBackgroundMask) {
    for (uint32_t i = 0; i < pixelCount; ++i) {
      if (frameBackgroundMask[i] > 0) {
        ++backgroundMaskPixels;
      }
    }
  }
  if (frameHasDynamic && frameDynaActive) {
    for (uint32_t i = 0; i < pixelCount; ++i) {
      if (frameDynaActive[i] > 0) {
        ++dynamicActivePixels;
        if (frameDyna && frameDyna[i] > 0) {
          ++dynamicNonZeroPixels;
        }
      }
    }
  }

  const uint64_t colorsHash =
      frameColors ? DebugHashBytesFNV1a64(frameColors,
                                          (size_t)pixelCount * sizeof(uint16_t))
                  : 0;
  const uint64_t backgroundMaskHash =
      frameBackgroundMask
          ? DebugHashBytesFNV1a64(frameBackgroundMask, (size_t)pixelCount)
          : 0;
  const uint64_t backgroundHash =
      frameBackground
          ? DebugHashBytesFNV1a64(frameBackground,
                                  (size_t)pixelCount * sizeof(uint16_t))
          : 0;
  const uint64_t dynaHash =
      (frameHasDynamic && frameDyna)
          ? DebugHashBytesFNV1a64(frameDyna, (size_t)pixelCount)
          : 0;
  const uint64_t dynaActiveHash =
      (frameHasDynamic && frameDynaActive)
          ? DebugHashBytesFNV1a64(frameDynaActive, (size_t)pixelCount)
          : 0;
  const uint64_t dynaColorsHash =
      (frameHasDynamic && frameDynaColors)
          ? DebugHashBytesFNV1a64(frameDynaColors,
                                  (size_t)MAX_DYNA_SETS_PER_FRAME_V2 *
                                      g_serumData.nocolors * sizeof(uint16_t))
          : 0;
  const uint64_t rotationHash =
      colorRotations ? DebugHashBytesFNV1a64(colorRotations,
                                             (size_t)MAX_COLOR_ROTATION_V2 *
                                                 MAX_LENGTH_COLOR_ROTATION *
                                                 sizeof(uint16_t))
                     : 0;

  Log("Serum debug stage assets: frameId=%u inputCrc=%u stage=%s "
      "backgroundId=%u colorsHash=%llu backgroundMaskHash=%llu "
      "backgroundHash=%llu backgroundPixels=%u dynamic=%s "
      "dynaHash=%llu dynaActiveHash=%llu dynaColorsHash=%llu "
      "dynamicPixels=%u dynamicNonZero=%u rotationHash=%llu",
      frameId, inputCrc, isExtra ? "assets-extra" : "assets", backgroundId,
      static_cast<unsigned long long>(colorsHash),
      static_cast<unsigned long long>(backgroundMaskHash),
      static_cast<unsigned long long>(backgroundHash), backgroundMaskPixels,
      frameHasDynamic ? "true" : "false",
      static_cast<unsigned long long>(dynaHash),
      static_cast<unsigned long long>(dynaActiveHash),
      static_cast<unsigned long long>(dynaColorsHash), dynamicActivePixels,
      dynamicNonZeroPixels, static_cast<unsigned long long>(rotationHash));
}

static bool DebugTraceSpritesForCurrentInput() {
  return DebugTraceMatchesInputCrc(g_debugCurrentInputCrc);
}

static void DebugLogSpriteCheckStart(uint32_t frameId, uint32_t candidateCount,
                                     bool hasCandidateSidecars,
                                     bool frameHasShapeCandidates) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprites start: frameId=%u inputCrc=%u candidates=%u "
      "sidecars=%s shapeCandidates=%s",
      frameId, g_debugCurrentInputCrc, candidateCount,
      hasCandidateSidecars ? "true" : "false",
      frameHasShapeCandidates ? "true" : "false");
}

static void DebugLogSpriteCandidate(uint32_t frameId, uint16_t spriteId,
                                    uint8_t spriteSlot, bool usesShape,
                                    uint32_t detectCount, short minxBB,
                                    short minyBB, short maxxBB, short maxyBB,
                                    int spriteWidth, int spriteHeight) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprite candidate: frameId=%u inputCrc=%u spriteId=%u "
      "slot=%u shape=%s detectCount=%u bbox=[%d,%d..%d,%d] size=%dx%d",
      frameId, g_debugCurrentInputCrc, spriteId, spriteSlot,
      usesShape ? "true" : "false", detectCount, minxBB, minyBB, maxxBB, maxyBB,
      spriteWidth, spriteHeight);
}

static void DebugLogSpriteDetectionWord(uint32_t frameId, uint16_t spriteId,
                                        uint32_t detectionIndex,
                                        uint32_t detectionWord, short frax,
                                        short fray, short offsx, short offsy,
                                        short detw, short deth) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprite detection: frameId=%u inputCrc=%u spriteId=%u "
      "detectIndex=%u word=%u framePos=(%d,%d) area=(%d,%d %dx%d)",
      frameId, g_debugCurrentInputCrc, spriteId, detectionIndex, detectionWord,
      frax, fray, offsx, offsy, detw, deth);
}

static void DebugLogSpriteRejected(uint32_t frameId, uint16_t spriteId,
                                   uint8_t spriteSlot, const char* reason,
                                   uint32_t detectionIndex, short frax,
                                   short fray, short offsx, short offsy,
                                   uint32_t detailA = 0, uint32_t detailB = 0,
                                   uint32_t detailC = 0, uint32_t detailD = 0) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprite rejected: frameId=%u inputCrc=%u spriteId=%u "
      "slot=%u reason=%s detectIndex=%u framePos=(%d,%d) area=(%d,%d) "
      "detailA=%u detailB=%u detailC=%u detailD=%u",
      frameId, g_debugCurrentInputCrc, spriteId, spriteSlot, reason,
      detectionIndex, frax, fray, offsx, offsy, detailA, detailB, detailC,
      detailD);
}

static void DebugLogSpriteAccepted(uint32_t frameId, uint16_t spriteId,
                                   uint8_t spriteSlot, uint16_t frameX,
                                   uint16_t frameY, uint16_t spriteX,
                                   uint16_t spriteY, uint16_t width,
                                   uint16_t height, bool duplicate) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprite accepted: frameId=%u inputCrc=%u spriteId=%u "
      "slot=%u frame=(%u,%u) sprite=(%u,%u) size=%ux%u duplicate=%s",
      frameId, g_debugCurrentInputCrc, spriteId, spriteSlot, frameX, frameY,
      spriteX, spriteY, width, height, duplicate ? "true" : "false");
}

static void DebugLogSpriteCheckResult(uint32_t frameId, uint8_t nspr) {
  if (!DebugSpriteVerboseEnabled() || !DebugTraceSpritesForCurrentInput()) {
    return;
  }
  Log("Serum debug sprites result: frameId=%u inputCrc=%u matches=%u", frameId,
      g_debugCurrentInputCrc, nspr);
}

SERUM_API void Serum_SetLogCallback(Serum_LogCallback callback,
                                    const void* userData) {
  SERUM_API_GUARD_START("Serum_SetLogCallback")
  g_serumData.SetLogCallback(callback, userData);
  logCallback = callback;
  logUserData = userData;
  SERUM_API_GUARD_END_VOID("Serum_SetLogCallback")
}

#if defined(_WIN32) || defined(_WIN64) || defined(__APPLE__) || \
    defined(__ANDROID__)
bool is_real_machine() { return false; }
#else
// On a real pinball machine, we have a lot of frames, the colorization might
// not handle or display correctly as they don't appear on a virtual pinball
// machine:
// - error messages
// - system diagnostics
// - settings menu
// - tools like motor adjustments
// - coin door open warnings
// - older or patched ROM versions
// - ...
// Falling back to monochrome in such situations might help.
// As a simpliefied approach, we assume that a Raspberry Pi running Linux is
// used to handle Serum on a real pinball machine. If there is other hardware,
// it needs to be added here.
bool is_real_machine() {
  static std::optional<bool> cached;
  if (cached.has_value()) return *cached;

  std::ifstream model_file("/proc/device-tree/model");
  if (model_file.is_open()) {
    std::string model;
    std::getline(model_file, model);
    cached = (model.find("Raspberry") != std::string::npos);
  } else {
    cached = false;
  }
  return *cached;
}
#endif

// An is256x64 project has exactly one geometry: a 256x64 ROM frame, a 128x32
// original plane and, when there is one, a 256x64 extra plane. The native
// accessors and every buffer sized from them rely on it.
static bool ValidateNativeGeometry(const char* sourceTag) {
  if (!g_serumData.is256x64) return true;
  const bool hasExtra =
      g_serumData.fwidth_extra > 0 || g_serumData.fheight_extra > 0;
  if (g_serumData.fwidth != 128 || g_serumData.fheight != 32 ||
      (hasExtra &&
       (g_serumData.fwidth_extra != 256 || g_serumData.fheight_extra != 64))) {
    Log("Invalid 256x64 project geometry in %s: %ux%u with extra %ux%u "
        "(expected 128x32 with extra 256x64)",
        sourceTag, g_serumData.fwidth, g_serumData.fheight,
        g_serumData.fwidth_extra, g_serumData.fheight_extra);
    return false;
  }
  return true;
}

static bool ValidateLoadedGeometry(bool isV2, const char* sourceTag) {
  auto is_valid_frame = [](uint32_t width, uint32_t height) -> bool {
    return width > 0 && height > 0 && width <= MAX_FRAME_WIDTH &&
           height <= MAX_FRAME_HEIGHT;
  };

  if (!is_valid_frame(g_serumData.fwidth, g_serumData.fheight)) {
    Log("Invalid frame size in %s: %ux%u", sourceTag, g_serumData.fwidth,
        g_serumData.fheight);
    return false;
  }

  if (isV2) {
    if (g_serumData.fheight != 32 && g_serumData.fheight != 64) {
      Log("Invalid base frame height in %s: %u (expected 32 or 64)", sourceTag,
          g_serumData.fheight);
      return false;
    }

    const bool hasExtra =
        (g_serumData.fwidth_extra > 0 || g_serumData.fheight_extra > 0);
    if (hasExtra) {
      if (!is_valid_frame(g_serumData.fwidth_extra,
                          g_serumData.fheight_extra)) {
        Log("Invalid extra frame size in %s: %ux%u", sourceTag,
            g_serumData.fwidth_extra, g_serumData.fheight_extra);
        return false;
      }
      if (g_serumData.fheight_extra != 32 && g_serumData.fheight_extra != 64) {
        Log("Invalid extra frame height in %s: %u (expected 32 or 64)",
            sourceTag, g_serumData.fheight_extra);
        return false;
      }
    }
  } else {
    if (g_serumData.nccolors == 0 || g_serumData.nccolors > 64) {
      Log("Invalid palette size in %s: nccolors=%u", sourceTag,
          g_serumData.nccolors);
      return false;
    }
  }

  return true;
}

static std::string to_lower(const std::string& str) {
  std::string lower_str;
  std::transform(str.begin(), str.end(), std::back_inserter(lower_str),
                 [](unsigned char c) { return std::tolower(c); });
  return lower_str;
}

static std::optional<std::string> find_case_insensitive_file(
    const std::string& dir_path, const std::string& filename) {
  std::string path_copy =
      dir_path;  // make a copy to avoid modifying the original string

  if (!std::filesystem::exists(path_copy) ||
      !std::filesystem::is_directory(path_copy)) {
    Log("Directory does not exist: %s", dir_path.c_str());
    return std::nullopt;
  }

  std::string lower_filename = to_lower(filename);

  try {
    for (const auto& entry : std::filesystem::directory_iterator(path_copy)) {
      if (entry.is_regular_file()) {
        std::string entry_filename = entry.path().filename().string();
        if (to_lower(entry_filename) == lower_filename)
          return entry.path().string();
      }
    }
  } catch (const std::filesystem::filesystem_error& e) {
    Log("Filesystem error when accessing %s: %s", dir_path.c_str(), e.what());
    return std::nullopt;
  }

  Log("File %s not found in directory %s", filename.c_str(), dir_path.c_str());
  return std::nullopt;
}

void Free_element(void** ppElement) {
  // free a malloc block and set its pointer to NULL
  if (ppElement && *ppElement) {
    free(*ppElement);
    *ppElement = NULL;
  }
}

void Serum_free(void) {
  // Free the memory for a full Serum whatever the format version
  g_serumData.Clear();

  Free_element((void**)&framechecked);
  Free_element((void**)&mySerum.frame);
  Free_element((void**)&mySerum.frame32);
  Free_element((void**)&mySerum.frame64);
  Free_element((void**)&mySerum.palette);
  Free_element((void**)&mySerum.rotations);
  Free_element((void**)&mySerum.rotations32);
  Free_element((void**)&mySerum.rotations64);
  Free_element((void**)&mySerum.rotationsinframe32);
  Free_element((void**)&mySerum.rotationsinframe64);
  Free_element((void**)&mySerum.modifiedelements32);
  Free_element((void**)&mySerum.modifiedelements64);
  Free_element((void**)&frameshape);
  Free_element((void**)&scaledLayerCoverage);
  Free_element((void**)&frameLayerCoverage);
  Free_element((void**)&separatorMask);
  Free_element((void**)&separatorFreeFrame);
  Free_element((void**)&separatorOnlyFrame);
  Free_element((void**)&separatorRowCount);
  Free_element((void**)&separatorDescends);
  Free_element((void**)&separatorShapes);
  Free_element((void**)&separatorShapeOf);
  Free_element((void**)&separatorShapeStart);
  Free_element((void**)&separatorTextFrame);
  romFrameForUpscale = NULL;
  Free_element((void**)&upscaleIndexPlane);
  Free_element((void**)&upscaleBackgroundFreeIndexPlane);
  Free_element((void**)&upscaleFillMarked);
  Free_element((void**)&upscaleFillColour);
  Free_element((void**)&upscaleFillUnderlay);
  Free_element((void**)&upscaleFillUnderlayRotation);
  separatorMaskValid = false;
  separatorMaskCount = 0;
  rememberedSeparatorCount = 0;
  serum_accel::ColorizationUnloaded();
  Free_element((void**)&sdDynaLayerMap);
  Free_element((void**)&sdShadowColour);
  Free_element((void**)&sdShadowClaim);
  Free_element((void**)&hdDynaLayerMap);
  shadowOffsetModeRuntime = SERUM_SHADOW_OFFSET_NATIVE;
  scaledLayerHasCoverage = false;
  cromloaded = false;
  ResetLights();
  ResetDof();
  upscaleRomOverride = NULL;
  lastfound = 0;
  lastfound_normal = 0;
  lastfound_scene = 0;
  lastframe_full_crc_normal = 0;
  lastUpscaledSdCrc = 0;
  lastUpscaledSdValid = false;
  lastReportedOutputCrc = 0;
  lastReportedRotationCrc = 0;
  lastReportedOutputValid = false;
  sameOutputReportCount = 0;
  lastframe_full_crc_scene = 0;
  first_match_normal = true;
  first_match_scene = true;
  // No scene runs and no trigger was reported in a colorization loaded next:
  // a background scene left running would take the first frame that fires
  // its trigger for its continuation (IDENTIFY_SAME_FRAME), and the trigger
  // would not be reported again within its repeat timeout.
  sceneFrameCount = 0;
  sceneCurrentFrame = 0;
  sceneBackward = false;
  sceneGroup = 1;
  sceneDurationPerFrame = 0;
  sceneInterruptable = false;
  sceneStartImmediately = false;
  sceneRepeatCount = 0;
  sceneFollowUpId = -1;
  scenePendingId = -1;
  sceneOptionFlags = 0;
  sceneIsLastBackgroundFrame = false;
  lastFrameId = 0;
  lastTriggerID = 0xffffffff;
  lasttriggerTimestamp = 0;
  lastPupTriggerID = 0xffffffff;
  lastPupTriggerTimestamp = 0;
  firstUnknownFrameTimestamp = 0;
  sceneEndHoldUntilMs = 0;
  sceneEndHoldDurationMs = 0;
  sceneNextFrameAtMs = 0;
  sceneIsLastForegroundFrame = false;
  sceneBackgroundWidth = 0;
  sceneBackgroundHeight = 0;
  monochromeMode = false;
  monochromePaletteMode = false;
  monochromePaletteV2Length = 0;
  isoriginalrequested = true;
  isextrarequested = false;
  isoriginalfallbackrequested = false;
  runtimeScalingAlgorithm = SERUM_SCALING_SCALE2X;
  upscaleExtraFromOriginal = false;
  masterPlaneWidth32 = 0;
  allocatedPlaneWidth64 = 0;
  originalPlaneRequestedByCaller = false;
  extraPlaneIsDerived = false;
  g_sceneResumeState.clear();
  g_criticalTriggerMaskShapes.clear();
  ResetNotice();
  ClearLastErrorMessage();

  g_serumData.sceneGenerator->Reset();
}

SERUM_API const char* Serum_GetVersion() {
  SERUM_API_GUARD_START("Serum_GetVersion")
  return SERUM_VERSION;
  SERUM_API_GUARD_END("Serum_GetVersion", "")
}

SERUM_API const char* Serum_GetMinorVersion() {
  SERUM_API_GUARD_START("Serum_GetMinorVersion")
  return SERUM_MINOR_VERSION;
  SERUM_API_GUARD_END("Serum_GetMinorVersion", "")
}

SERUM_API const char* Serum_GetLastErrorMessage() { return g_lastErrorMessage; }

uint32_t crc32_fast(uint8_t* s, uint32_t n)
// computing a buffer CRC32, version with no mask nor shapemode
{
  return serum_accel::Crc32(s, n);
}

uint32_t crc32_fast_shape(uint8_t* s, uint32_t n)
// computing a buffer CRC32, version with shapemode and no mask
{
  return serum_accel::Crc32Shape(s, n);
}

uint32_t crc32_fast_mask(uint8_t* source, uint8_t* mask, uint32_t n)
// computing a buffer CRC32 on the non-masked area, version with a mask and no
// shape mode
{
  return serum_accel::Crc32Masked(source, mask, n);
}

uint32_t crc32_fast_mask_shape(uint8_t* source, uint8_t* mask, uint32_t n)
// computing a buffer CRC32 on the non-masked area, version with a mask and
// shape mode
{
  return serum_accel::Crc32MaskedShape(source, mask, n);
}

uint32_t calc_crc32(uint8_t* source, uint8_t mask, uint32_t n, uint8_t Shape) {
  const uint32_t pixels = NativeFramePixels();
  if (mask < 255) {
    uint8_t* pmask = g_serumData.compmasks[mask];
    if (Shape == 1)
      return crc32_fast_mask_shape(source, pmask, pixels);
    else
      return crc32_fast_mask(source, pmask, pixels);
  } else if (Shape == 1)
    return crc32_fast_shape(source, pixels);
  return crc32_fast(source, pixels);
}

// Optional block after the last block of a v2 cROM: the scenes and scaling
// settings of the colorization, for an editor that keeps them itself. A cROM
// without it ends before it, and a library that does not know it stops
// reading before it.
//   uint32 magic "SCX1", uint32 payload size, then the payload:
//   uint32 contents: kCromSettingsScenes | kCromSettingsScaling
//   scenes:  uint32 count, then per scene uint16 sceneId, frameCount,
//            durationPerFrame and uint8 interruptable, startMode, repeat,
//            frameGroups, random, autoStart, sceneOptions (13 bytes)
//   scaling: uint8 algorithm, uint8 shadow offset mode
//   lights:  uint32 effect count, per effect uint8 mode, uint8 options,
//            uint16 speed, uint32 duration in ms, uint32 colors[3], uint8
//            brightness, three bytes 0 (24 bytes, Serum_Light_Effect); the
//            default of each of the SERUM_LIGHT_CHANNELS channels as an
//            action; uint32 frame count, per frame uint32 frame ID and an
//            action per channel, by ascending frame ID. An action is uint8
//            kind (SERUM_LIGHT_*), uint8 0, uint16 effect index, uint32 color
//            (8 bytes).
//   original-only dynamic sets: uint32 frame count, per frame uint32 frame ID
//            and uint32 set mask (bit n for dynamic set n, not 0), by
//            ascending frame ID (see SerumOriginalOnlySets).
//   scene frames: uint32 frame count, per frame uint32 frame ID, uint16 scene
//            ID, uint16 frame index, uint8 frame group (from 1), uint8 0, by
//            ascending frame ID (see SerumSceneFrame). The frames of scenes
//            are then exactly these, with none found by its scene marker.
//   DOF events: uint32 frame count, per frame uint32 frame ID and uint32 event
//            count (not 0), then per event uint8 type (a capital letter),
//            uint8 flags (1: with a turn-off value), two bytes 0, int32
//            number, int32 value, int32 turn-off value (16 bytes); by
//            ascending frame ID (see SerumDofFrame).
//   frame triggers: uint32 frame count, per frame uint32 frame ID, then its
//            PUP trigger (below 50000), scene trigger (below 65431) and
//            monochrome trigger (65431 or 65432), uint32 each, 0xffffffff for
//            none (16 bytes); by ascending frame ID. The frames' triggers are
//            then these, the triggers of the frame block ignored.
//   scene variants: uint32 count, per variant uint16 scene ID and uint16 ID of
//            the scene whose frames it plays (SceneGenerator::setSceneBase());
//            both are scenes of the block, the base no variant.
//   sprite offsets: uint32 count, per slot uint32 frame ID, uint8 slot, uint8
//            0, int16 x, int16 y (10 bytes; not both 0), by ascending frame ID
//            and slot: the sprite found through that slot is drawn moved by
//            the offset (see SerumSpriteOffset).
//   notice frame: uint32 frame ID, then its ROM frame (the frame size of the
//            colorization, a byte per pixel): the frame libserum shows when
//            the cROMc was modified after it was signed (see
//            SerumData::noticeFrameId). It is never identified.
//   colorization text: uint32 byte count, then UTF-8 text: the author, the
//            license and the terms of use, stored readable in the cROMc
//            header (SerumData::colorizationText).
//   follow-up scenes: uint32 count, per scene uint16 scene ID and uint16 ID of
//            the scene that starts when it has finished
//            (SceneGenerator::setSceneNext()); both are scenes of the block,
//            not the same.
//   scene frame durations: uint32 count, per frame uint16 scene ID, uint8
//            frame group (from 1), uint8 0, uint16 frame index, uint16
//            duration in ms (not 0) (8 bytes): how long the frame shows when
//            that scene plays, in place of its duration per frame
//            (SceneGenerator::setFrameDuration()). A variant has its own,
//            within its base's frames.
// Bytes after these are ignored, so fields can be appended to the payload.
static constexpr uint32_t kCromSettingsMagic = 0x31584353;  // "SCX1"
static constexpr uint32_t kCromSettingsScenes = 1;
static constexpr uint32_t kCromSettingsScaling = 2;
static constexpr uint32_t kCromSettingsLights = 4;
static constexpr uint32_t kCromSettingsOriginalOnlySets = 8;
static constexpr uint32_t kCromSettingsSceneFrames = 16;
static constexpr uint32_t kCromSettingsSceneFrameBytes = 10;
static constexpr uint32_t kCromSettingsDofEvents = 32;
static constexpr uint32_t kCromSettingsDofEventBytes = 16;
static constexpr uint32_t kCromSettingsFrameTriggers = 64;
static constexpr uint32_t kCromSettingsSceneVariants = 128;
static constexpr uint32_t kCromSettingsSpriteOffsets = 256;
static constexpr uint32_t kCromSettingsNoticeFrame = 512;
static constexpr uint32_t kCromSettingsColorizationText = 1024;
static constexpr uint32_t kCromSettingsSceneFollowUps = 2048;
static constexpr uint32_t kCromSettingsSceneFrameDurations = 4096;
static constexpr uint32_t kCromSettingsSceneFrameDurationBytes = 8;
static constexpr uint32_t kCromSettingsSpriteOffsetBytes = 10;
static constexpr uint32_t kCromSettingsLightEffectBytes = 24;
static constexpr uint32_t kCromSettingsLightActionBytes = 8;
static constexpr uint32_t kCromSettingsSceneBytes = 13;
static constexpr uint32_t kCromSettingsMaxScenes = 100000;
static constexpr uint32_t kCromSettingsMaxBytes = 16u << 20;

// Applies the block from the payload; false when it is malformed.
static bool ApplyCromSettings(const std::vector<uint8_t>& payload) {
  size_t offset = 0;
  const auto take = [&](void* dst, size_t bytes) {
    if (bytes > payload.size() - offset) return false;
    memcpy(dst, payload.data() + offset, bytes);
    offset += bytes;
    return true;
  };
  uint32_t contents = 0;
  if (!take(&contents, sizeof(contents))) return false;
  if (contents & kCromSettingsScenes) {
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) || count > kCromSettingsMaxScenes ||
        (uint64_t)count * kCromSettingsSceneBytes > payload.size() - offset)
      return false;
    std::vector<SceneData> scenes(count);
    for (SceneData& scene : scenes) {
      uint8_t flags[7];
      if (!take(&scene.sceneId, sizeof(scene.sceneId)) ||
          !take(&scene.frameCount, sizeof(scene.frameCount)) ||
          !take(&scene.durationPerFrame, sizeof(scene.durationPerFrame)) ||
          !take(flags, sizeof(flags)))
        return false;
      scene.interruptable = flags[0] != 0;
      // An unknown start mode starts immediately, as any value but 0 did
      // before SERUM_SCENE_START_WITH_NEXT_FRAME.
      scene.startMode = flags[1] <= SERUM_SCENE_START_WITH_NEXT_FRAME
                            ? flags[1]
                            : SERUM_SCENE_START_IMMEDIATELY;
      scene.repeat = flags[2];
      scene.frameGroups = flags[3] == 0 ? 1 : flags[3];
      scene.random = flags[4] != 0;
      scene.autoStart = flags[5];
      scene.sceneOptions = flags[6];
    }
    g_serumData.sceneGenerator->setSceneData(scenes);
    g_serumData.scenesFromColorization = true;
  }
  if (contents & kCromSettingsScaling) {
    uint8_t scaling[2];
    if (!take(scaling, sizeof(scaling))) return false;
    // Two algorithms; anything else reads as the default, as in a cROMc.
    g_serumData.scalingAlgorithm = scaling[0] == SERUM_SCALING_LINE_DOUBLING
                                       ? SERUM_SCALING_LINE_DOUBLING
                                       : SERUM_SCALING_SCALE2X;
    g_serumData.shadowOffsetMode =
        scaling[1] == SERUM_SHADOW_OFFSET_PROPORTIONAL
            ? SERUM_SHADOW_OFFSET_PROPORTIONAL
            : SERUM_SHADOW_OFFSET_NATIVE;
    g_serumData.scalingFromColorization = true;
  }
  if (contents & kCromSettingsLights) {
    const auto takeAction = [&](SerumLightAction& action) {
      uint8_t bytes[kCromSettingsLightActionBytes];
      if (!take(bytes, sizeof(bytes)) || bytes[0] > SERUM_LIGHT_OFF)
        return false;
      action.kind = bytes[0];
      memcpy(&action.effect, bytes + 2, sizeof(action.effect));
      memcpy(&action.color, bytes + 4, sizeof(action.color));
      return true;
    };
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) || count > 0x10000 ||
        (uint64_t)count * kCromSettingsLightEffectBytes >
            payload.size() - offset)
      return false;
    std::vector<SerumLightEffectData> effects(count);
    for (SerumLightEffectData& data : effects) {
      Serum_Light_Effect& effect = data.effect;
      uint8_t reserved[3];
      if (!take(&effect.mode, 1) || !take(&effect.options, 1) ||
          !take(&effect.speed, 2) || !take(&effect.durationMs, 4) ||
          !take(effect.colors, sizeof(effect.colors)) ||
          !take(&effect.brightness, 1) || !take(reserved, sizeof(reserved)))
        return false;
    }
    SerumLightAction defaults[SERUM_LIGHT_CHANNELS];
    for (SerumLightAction& action : defaults) {
      if (!takeAction(action)) return false;
    }
    uint32_t frames = 0;
    const uint64_t frameBytes =
        4 + SERUM_LIGHT_CHANNELS * kCromSettingsLightActionBytes;
    if (!take(&frames, sizeof(frames)) ||
        (uint64_t)frames * frameBytes > payload.size() - offset)
      return false;
    std::vector<SerumLightFrame> lightFrames(frames);
    for (size_t i = 0; i < lightFrames.size(); ++i) {
      SerumLightFrame& frame = lightFrames[i];
      if (!take(&frame.frameId, sizeof(frame.frameId)) ||
          (i > 0 && frame.frameId <= lightFrames[i - 1].frameId))
        return false;
      for (SerumLightAction& action : frame.channels) {
        if (!takeAction(action)) return false;
      }
    }
    const auto validEffect = [&](const SerumLightAction& action) {
      return action.kind != SERUM_LIGHT_EFFECT || action.effect < count;
    };
    for (const SerumLightAction& action : defaults) {
      if (!validEffect(action)) return false;
    }
    for (const SerumLightFrame& frame : lightFrames) {
      for (const SerumLightAction& action : frame.channels) {
        if (!validEffect(action)) return false;
      }
    }
    g_serumData.hasLights = true;
    g_serumData.lightEffects = std::move(effects);
    std::copy(std::begin(defaults), std::end(defaults),
              g_serumData.lightDefaults);
    g_serumData.lightFrames = std::move(lightFrames);
  }
  if (contents & kCromSettingsOriginalOnlySets) {
    uint32_t frames = 0;
    if (!take(&frames, sizeof(frames)) ||
        (uint64_t)frames * 8 > payload.size() - offset)
      return false;
    std::vector<SerumOriginalOnlySets> sets(frames);
    for (size_t i = 0; i < sets.size(); ++i) {
      if (!take(&sets[i].frameId, sizeof(sets[i].frameId)) ||
          !take(&sets[i].sets, sizeof(sets[i].sets)) || sets[i].sets == 0 ||
          (i > 0 && sets[i].frameId <= sets[i - 1].frameId))
        return false;
    }
    g_serumData.originalOnlySets = std::move(sets);
  }
  if (contents & kCromSettingsSceneFrames) {
    uint32_t frames = 0;
    if (!take(&frames, sizeof(frames)) ||
        (uint64_t)frames * kCromSettingsSceneFrameBytes >
            payload.size() - offset)
      return false;
    std::vector<SerumSceneFrame> sceneFrames(frames);
    for (size_t i = 0; i < sceneFrames.size(); ++i) {
      SerumSceneFrame& frame = sceneFrames[i];
      uint8_t group[2];
      if (!take(&frame.frameId, sizeof(frame.frameId)) ||
          !take(&frame.sceneId, sizeof(frame.sceneId)) ||
          !take(&frame.frameIndex, sizeof(frame.frameIndex)) ||
          !take(group, sizeof(group)) || group[0] == 0 ||
          frame.frameId >= g_serumData.nframes ||
          (i > 0 && frame.frameId <= sceneFrames[i - 1].frameId))
        return false;
      frame.group = group[0];
    }
    g_serumData.sceneFramesFromColorization = true;
    g_serumData.sceneFrames = std::move(sceneFrames);
  }
  if (contents & kCromSettingsDofEvents) {
    uint32_t frames = 0;
    if (!take(&frames, sizeof(frames)) ||
        (uint64_t)frames * 8 > payload.size() - offset)
      return false;
    std::vector<SerumDofFrame> dofFrames(frames);
    for (size_t i = 0; i < dofFrames.size(); ++i) {
      SerumDofFrame& frame = dofFrames[i];
      uint32_t count = 0;
      if (!take(&frame.frameId, sizeof(frame.frameId)) ||
          !take(&count, sizeof(count)) || count == 0 ||
          frame.frameId >= g_serumData.nframes ||
          (i > 0 && frame.frameId <= dofFrames[i - 1].frameId) ||
          (uint64_t)count * kCromSettingsDofEventBytes >
              payload.size() - offset)
        return false;
      frame.events.resize(count);
      for (SerumDofEvent& event : frame.events) {
        uint8_t head[4];
        if (!take(head, sizeof(head)) || head[0] < 'A' || head[0] > 'Z' ||
            head[1] > 1 || !take(&event.number, sizeof(event.number)) ||
            !take(&event.value, sizeof(event.value)) ||
            !take(&event.offValue, sizeof(event.offValue)))
          return false;
        event.type = (char)head[0];
        event.hasOff = head[1] != 0;
      }
    }
    g_serumData.dofFrames = std::move(dofFrames);
  }
  if (contents & kCromSettingsFrameTriggers) {
    uint32_t frames = 0;
    if (!take(&frames, sizeof(frames)) ||
        (uint64_t)frames * 16 > payload.size() - offset)
      return false;
    uint32_t none = 0xffffffff;
    for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
      g_serumData.triggerIDs.set(frameId, &none, 1);
    }
    g_serumData.pupTriggerIDs.clear();
    g_serumData.monochromeTriggerIDs.clear();
    uint32_t previous = 0;
    for (uint32_t i = 0; i < frames; ++i) {
      uint32_t frameId = 0, pup = 0, scene = 0, monochrome = 0;
      if (!take(&frameId, 4) || !take(&pup, 4) || !take(&scene, 4) ||
          !take(&monochrome, 4) || frameId >= g_serumData.nframes ||
          (i > 0 && frameId <= previous) ||
          (pup != none && pup >= PUP_TRIGGER_MAX_THRESHOLD) ||
          (scene != none && scene >= MONOCHROME_PALETTE_TRIGGER_ID) ||
          (monochrome != none && monochrome != MONOCHROME_TRIGGER_ID &&
           monochrome != MONOCHROME_PALETTE_TRIGGER_ID))
        return false;
      previous = frameId;
      if (pup != none) g_serumData.pupTriggerIDs.set(frameId, &pup, 1);
      if (scene != none) g_serumData.triggerIDs.set(frameId, &scene, 1);
      if (monochrome != none)
        g_serumData.monochromeTriggerIDs.set(frameId, &monochrome, 1);
    }
    g_serumData.frameTriggersFromColorization = true;
  }
  if (contents & kCromSettingsSceneVariants) {
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) ||
        (uint64_t)count * 4 > payload.size() - offset)
      return false;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t sceneId = 0, baseSceneId = 0;
      if (!take(&sceneId, 2) || !take(&baseSceneId, 2) ||
          !g_serumData.sceneGenerator->setSceneBase(sceneId, baseSceneId))
        return false;
    }
  }
  if (contents & kCromSettingsSpriteOffsets) {
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) ||
        (uint64_t)count * kCromSettingsSpriteOffsetBytes >
            payload.size() - offset)
      return false;
    std::vector<SerumSpriteOffset> offsets;
    offsets.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      SerumSpriteOffset entry;
      uint8_t zero = 0;
      if (!take(&entry.frameId, 4) || !take(&entry.slot, 1) ||
          !take(&zero, 1) || !take(&entry.x, 2) || !take(&entry.y, 2) ||
          entry.frameId >= g_serumData.nframes ||
          entry.slot >= g_serumData.SpritesPerFrame() ||
          (entry.x == 0 && entry.y == 0) ||
          (!offsets.empty() && (entry.frameId < offsets.back().frameId ||
                                (entry.frameId == offsets.back().frameId &&
                                 entry.slot <= offsets.back().slot))))
        return false;
      offsets.push_back(entry);
    }
    g_serumData.spriteOffsets = std::move(offsets);
  }
  if (contents & kCromSettingsNoticeFrame) {
    uint32_t frameId = 0;
    const uint32_t pixels = NativeFramePixels();
    if (!take(&frameId, 4) || frameId >= g_serumData.nframes ||
        pixels > payload.size() - offset)
      return false;
    g_serumData.noticeFrameId = frameId;
    g_serumData.noticeOriginal.assign(payload.begin() + offset,
                                      payload.begin() + offset + pixels);
    offset += pixels;
  }
  if (contents & kCromSettingsColorizationText) {
    uint32_t bytes = 0;
    if (!take(&bytes, 4) || bytes > SerumData::kMaxColorizationTextBytes ||
        bytes > payload.size() - offset)
      return false;
    g_serumData.colorizationText.assign(
        reinterpret_cast<const char*>(payload.data()) + offset, bytes);
    offset += bytes;
  }
  if (contents & kCromSettingsSceneFollowUps) {
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) ||
        (uint64_t)count * 4 > payload.size() - offset)
      return false;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t sceneId = 0, nextSceneId = 0;
      if (!take(&sceneId, 2) || !take(&nextSceneId, 2) ||
          !g_serumData.sceneGenerator->setSceneNext(sceneId, nextSceneId))
        return false;
    }
  }
  if (contents & kCromSettingsSceneFrameDurations) {
    uint32_t count = 0;
    if (!take(&count, sizeof(count)) ||
        (uint64_t)count * kCromSettingsSceneFrameDurationBytes >
            payload.size() - offset)
      return false;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t sceneId = 0, frameIndex = 0, durationMs = 0;
      uint8_t group = 0, unused = 0;
      if (!take(&sceneId, 2) || !take(&group, 1) || !take(&unused, 1) ||
          !take(&frameIndex, 2) || !take(&durationMs, 2) ||
          !g_serumData.sceneGenerator->setFrameDuration(sceneId, group,
                                                        frameIndex, durationMs))
        return false;
    }
  }
  return true;
}

void Full_Reset_ColorRotations(void) {
  memset(colorshifts, 0, MAX_COLOR_ROTATIONS * sizeof(uint32_t));
  colorrotseruminit = GetMonotonicTimeMs();
  for (int ti = 0; ti < MAX_COLOR_ROTATIONS; ti++)
    colorshiftinittime[ti] = colorrotseruminit;
  memset(colorshifts32, 0, MAX_COLOR_ROTATION_V2 * sizeof(uint32_t));
  memset(colorshifts64, 0, MAX_COLOR_ROTATION_V2 * sizeof(uint32_t));
  for (int ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
    colorshiftinittime32[ti] = colorrotseruminit;
    colorshiftinittime64[ti] = colorrotseruminit;
  }
}

static bool IsExtra32Requested(const uint8_t flags) {
  return g_serumData.fheight == 64 && (flags & FLAG_REQUEST_32P_FRAMES) != 0;
}

static bool IsExtra64Requested(const uint8_t flags) {
  return g_serumData.fheight == 32 && (flags & FLAG_REQUEST_64P_FRAMES) != 0;
}

static bool IsOriginal32Requested(const uint8_t flags) {
  return g_serumData.fheight == 32 && (flags & FLAG_REQUEST_32P_FRAMES) != 0;
}

static bool IsOriginal64Requested(const uint8_t flags) {
  return g_serumData.fheight == 64 && (flags & FLAG_REQUEST_64P_FRAMES) != 0;
}

static bool PreferExtraOnlyModeRequested(const uint8_t flags) {
  const bool singleRequested = ((flags & FLAG_REQUEST_32P_FRAMES) != 0) ^
                               ((flags & FLAG_REQUEST_64P_FRAMES) != 0);
  if (!singleRequested) {
    return false;
  }
  return IsExtra32Requested(flags) || IsExtra64Requested(flags);
}

// The one plane of an is256x64 project is the 256x64 one. A 64p request asks
// for it. A 32p-only request asks for a plane that does not exist, and gets
// the 256x64 one instead exactly when FLAG_REQUEST_FALLBACK says the other
// plane will do -- the flag's meaning in every layout.
static bool NativePlaneRequested(const uint8_t flags) {
  return g_serumData.is256x64 && ((flags & FLAG_REQUEST_64P_FRAMES) != 0 ||
                                  ((flags & FLAG_REQUEST_32P_FRAMES) != 0 &&
                                   (flags & FLAG_REQUEST_FALLBACK) != 0));
}

static bool Allocate32OutputPlane(const uint8_t runtimeFlags) {
  // There is no 32p plane to fill, whatever was asked for.
  if (g_serumData.is256x64) return false;
  return (runtimeFlags & FLAG_REQUEST_32P_FRAMES) != 0 ||
         (isoriginalfallbackrequested && g_serumData.fheight == 32) ||
         // 32p content with a 64p request: the original plane is the render
         // target we upscale from, so it must exist even when the caller never
         // asked for it.
         upscaleExtraFromOriginal;
}

static bool Allocate64OutputPlane(const uint8_t runtimeFlags) {
  if (g_serumData.is256x64) return NativePlaneRequested(runtimeFlags);
  return (runtimeFlags & FLAG_REQUEST_64P_FRAMES) != 0 ||
         (isoriginalfallbackrequested && g_serumData.fheight == 64);
}

static void ConfigureRequestedOutputMode(const uint8_t runtimeFlags) {
  if (g_serumData.is256x64) {
    // The ROM frame is 256x64 and so is the only plane: the extra one, read
    // from the ROM frame pixel for pixel through the historical all-or-nothing
    // path that 64p-native content uses. Nothing is scaled in either
    // direction, so the original plane is neither a render target nor a
    // fallback, and layer mode stays off.
    isoriginalrequested = false;
    isoriginalfallbackrequested = false;
    upscaleExtraFromOriginal = false;
    originalPlaneRequestedByCaller = false;
    isextrarequested = NativePlaneRequested(runtimeFlags);
    return;
  }
  isoriginalrequested = IsOriginal32Requested(runtimeFlags) ||
                        IsOriginal64Requested(runtimeFlags);
  isextrarequested =
      IsExtra32Requested(runtimeFlags) || IsExtra64Requested(runtimeFlags);

  // 32p source content with a 64p output request. libserum owns the upscale in
  // this configuration so a colorization looks the same on every host, so the
  // original plane is always rendered as the source for frames that carry no
  // extra-resolution content. This makes FLAG_REQUEST_FALLBACK redundant for
  // this direction; it is still honoured for the 64p-content/32p-request
  // direction, where libserum does not scale.
  // Note: this runs before g_serumData.SerumVersion is populated on the source
  // path, so it must not test it. Both call sites are v2-only anyway.
  upscaleExtraFromOriginal = g_serumData.fheight == 32 &&
                             (runtimeFlags & FLAG_REQUEST_64P_FRAMES) != 0;
  originalPlaneRequestedByCaller =
      (runtimeFlags & FLAG_REQUEST_32P_FRAMES) != 0 &&
      g_serumData.fheight == 32;

  isoriginalfallbackrequested = PreferExtraOnlyModeRequested(runtimeFlags) &&
                                (runtimeFlags & FLAG_REQUEST_FALLBACK) != 0;
  if (upscaleExtraFromOriginal && !originalPlaneRequestedByCaller) {
    // 64p-only request: render the original plane exactly when the frame has no
    // extra content, then upscale it. This is the former FLAG_REQUEST_FALLBACK
    // path, now unconditional, with the upscale added.
    isoriginalfallbackrequested = true;
    isoriginalrequested = false;
  } else if (isoriginalfallbackrequested) {
    isoriginalrequested = false;
  }
  // When both planes are requested, isoriginalrequested stays true so the 32p
  // plane keeps being rendered natively for every frame; the upscale then only
  // fills frame64 on frames that carry no extra content.
}

static void ResetRotationPlane32(void) {
  if (mySerum.rotations32) {
    std::memset(
        mySerum.rotations32, 0,
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
  }
  for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ++ti) {
    colorrotnexttime32[ti] = 0;
    colorshifts32[ti] = 0;
  }
}

static void ResetRotationPlane64(void) {
  if (mySerum.rotations64) {
    std::memset(
        mySerum.rotations64, 0,
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
  }
  for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ++ti) {
    colorrotnexttime64[ti] = 0;
    colorshifts64[ti] = 0;
  }
}

static uint32_t BuildCurrentFrameChangedFlags(void) {
  uint32_t changedFlags = 0;
  if (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) {
    changedFlags |= FLAG_RETURNED_V2_ROTATED32;
  }
  if (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) {
    changedFlags |= FLAG_RETURNED_V2_ROTATED64;
  }
  return changedFlags;
}

// Sample a source plane at double its resolution.
//
// The algorithm itself lives in libframeutil so libserum's in-frame scaling and
// libdmdutil's display scaling cannot drift apart. This wrapper only binds it
// to the algorithm selected for the loaded colorization.
template <typename T>
static inline T SampleUpscaled2x(const T* source, uint32_t sourceWidth,
                                 uint32_t sourceHeight, uint32_t targetX,
                                 uint32_t targetY) {
  return FrameUtil::Helper::SampleUpscaled2x(source, sourceWidth, sourceHeight,
                                             targetX, targetY,
                                             RuntimeScalingAlgorithm());
}

// True when the matched frame carries usable HD *static* content: an authored
// extra-resolution frame plus, if it references one, an extra-resolution
// background.
//
// Deliberately does NOT require every referenced sprite to have an HD version
// (unlike the historical CheckExtraFrameAvailable). Sprites are their own layer
// now: one without HD art simply renders into the scaled layer instead of
// forcing the whole frame to discard its authored HD background and statics.
static bool HasHdStaticContent(uint32_t frID) {
  if (g_serumData.isextraframe[frID][0] == 0) return false;
  if (g_serumData.backgroundIDs[frID][0] < 0xffff &&
      g_serumData.isextrabackground[g_serumData.backgroundIDs[frID][0]][0] == 0)
    return false;
  return true;
}

static inline void MarkScaledLayer(uint32_t index) {
  if (!scaledLayerCoverage) return;
  scaledLayerCoverage[index] = 1;
  scaledLayerHasCoverage = true;
  // The separator mask describes the composited 32p plane, so any write to it
  // invalidates the mask. Sprites are why this matters: they draw after the
  // frame's own upscale and the plane is upscaled again afterwards, so a
  // separator a sprite draws has to be seen. Caching without this made the
  // post-sprite pass reuse the pre-sprite mask and miss it.
  separatorMaskValid = false;
}

static void ResetScaledLayerCoverage(void) {
  if (!scaledLayerCoverage) return;
  const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight;
  memset(scaledLayerCoverage, 0, px);
  if (sdDynaLayerMap) memset(sdDynaLayerMap, 0, px);
  if (sdShadowClaim) memset(sdShadowClaim, 0, px);
  sdShadowClaimAny = false;
  if (hdDynaLayerMap) memset(hdDynaLayerMap, 0, px * 4);
  if (upscaleFillMarked) memset(upscaleFillMarked, 0, px * 4);
  scaledLayerHasCoverage = false;
  separatorMaskValid = false;
}

// A thousands separator owns a narrow column that contains nothing else --
// judged one colour at a time.
//
// Per colour, because Scale2x only ever joins two pixels that share a colour.
// A comma can therefore only fuse with a digit of its own colour, and looking
// at one colour at a time makes the painted background disappear from the
// analysis: its pixels carry other colours. That is what defeated the earlier
// whole-frame version of this. It searched for text as maximal runs of rows
// carrying pixels, and a colorization that paints artwork behind its score has
// no empty row anywhere, so the whole frame collapsed into one band and not a
// single separator was ever found. It worked only on a black background.
//
// Within one colour the structure is unmistakable. On frame 241 of spagb_100,
// colour 0x9480 carries 23 pixels on row 29 -- the bottoms of "1,000,000" --
// and 2 on row 30, which are exactly its two comma tails.
//
// Digits never descend below the text's bottom line, so a column carrying that
// colour below it belongs to a separator. The separator is then everything of
// that colour in the column (or the two columns it may span), which starts at
// the bottom line or a little above it depending on the font.
//
// Column ownership is what rejects a descender such as a Q's tail: the tail's
// column also carries the glyph's body in the same colour, so its topmost
// pixel sits far above the bottom line and the candidate is discarded. It is
// equally what keeps a glyph's own pixels out of the mask -- marked pixels are
// pulled out of the frame Scale2x sees and stamped back line-doubled, so
// marking one would damage the letter around it.
// The picture around a separator that has to stay unchanged for it to be
// carried: its own pixels plus a one-row, two-column margin. Returns false if
// the window does not fit the fixed store, in which case it is not remembered.
static bool CaptureSeparatorWindow(const uint16_t* f, uint32_t W, uint32_t H,
                                   const uint32_t* px, uint32_t n,
                                   RememberedSeparator& out) {
  if (n == 0 || n > kSeparatorMaxComponent) return false;
  uint32_t minx = W, maxx = 0, miny = H, maxy = 0;
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t x = px[k] % W, y = px[k] / W;
    if (x < minx) minx = x;
    if (x > maxx) maxx = x;
    if (y < miny) miny = y;
    if (y > maxy) maxy = y;
  }
  out.x0 = (uint16_t)(minx >= 2 ? minx - 2 : 0);
  out.x1 = (uint16_t)(maxx + 2 < W ? maxx + 2 : W - 1);
  out.y0 = (uint16_t)(miny >= 1 ? miny - 1 : 0);
  out.y1 = (uint16_t)(maxy + 1 < H ? maxy + 1 : H - 1);
  const uint32_t wn =
      (uint32_t)(out.x1 - out.x0 + 1) * (uint32_t)(out.y1 - out.y0 + 1);
  if (wn > kSeparatorWindowMax) return false;
  uint32_t i = 0;
  for (uint32_t y = out.y0; y <= out.y1; ++y)
    for (uint32_t x = out.x0; x <= out.x1; ++x)
      out.win[i++] = f[(size_t)y * W + x];
  out.wn = (uint8_t)wn;
  out.n = (uint8_t)n;
  for (uint32_t k = 0; k < n; ++k) out.px[k] = px[k];
  return true;
}

// Is the picture around a remembered separator still the one it was found in?
static bool SeparatorWindowUnchanged(const uint16_t* f, uint32_t W, uint32_t H,
                                     const RememberedSeparator& r) {
  if (r.x1 >= W || r.y1 >= H) return false;
  uint32_t i = 0;
  for (uint32_t y = r.y0; y <= r.y1; ++y)
    for (uint32_t x = r.x0; x <= r.x1; ++x)
      if (f[(size_t)y * W + x] != r.win[i++]) return false;
  return true;
}

static uint32_t FindSeparatorRoot(uint32_t i) {
  SeparatorShape* const shapes = separatorShapes;
  while (shapes[i].parent != i) {
    shapes[i].parent = shapes[shapes[i].parent].parent;
    i = shapes[i].parent;
  }
  return i;
}

// The lower number stays the root, so a root is always the first of its set.
static uint32_t JoinSeparatorShapes(uint32_t a, uint32_t b) {
  a = FindSeparatorRoot(a);
  b = FindSeparatorRoot(b);
  if (a == b) return a;
  if (b < a) std::swap(a, b);
  separatorShapes[b].parent = a;
  return a;
}

// Split the text into its connected shapes, each of one shade, and link them by
// the column they start in. Returns how many there are.
//
// One pass over the pixels and one over the shapes. Only lit dynamic pixels
// cost more than a comparison.
static uint32_t FindSeparatorShapes(const uint16_t* f, uint32_t W, uint32_t H) {
  SeparatorShape* const shapes = separatorShapes;
  uint32_t* const shapeOf = separatorShapeOf;
  uint32_t count = 0;
  for (uint32_t y = 0; y < H; ++y)
    for (uint32_t x = 0; x < W; ++x) {
      const size_t i = (size_t)y * W + x;
      const uint16_t c = f[i];
      if (!c) {
        shapeOf[i] = 0;
        continue;
      }
      // The pixel above touches the three others that were visited, so they are
      // one shape already. So are the one to the left and the one above it.
      uint32_t at = 0;
      if (y > 0 && f[i - W] == c) {
        at = shapeOf[i - W];
      } else {
        if (x > 0 && f[i - 1] == c)
          at = shapeOf[i - 1];
        else if (x > 0 && y > 0 && f[i - W - 1] == c)
          at = shapeOf[i - W - 1];
        if (y > 0 && x + 1 < W && f[i - W + 1] == c)
          at = at ? JoinSeparatorShapes(at, shapeOf[i - W + 1])
                  : shapeOf[i - W + 1];
      }
      if (!at) {
        at = ++count;
        shapes[at] = {0, at,          0,           0,           0,
                      c, (uint16_t)x, (uint16_t)y, (uint16_t)x, (uint16_t)y};
      }
      shapeOf[i] = at;
      SeparatorShape& s = shapes[at];
      s.n++;
      if (x < s.x0) s.x0 = (uint16_t)x;
      if (x > s.x1) s.x1 = (uint16_t)x;
      s.y1 = (uint16_t)y;
    }

  // Collect what was joined in its root and point every pixel at it.
  for (uint32_t i = count; i > 0; --i) {
    const uint32_t root = FindSeparatorRoot(i);
    if (root == i) continue;
    SeparatorShape& r = shapes[root];
    const SeparatorShape& s = shapes[i];
    r.n += s.n;
    if (s.x0 < r.x0) r.x0 = s.x0;
    if (s.x1 > r.x1) r.x1 = s.x1;
    if (s.y0 < r.y0) r.y0 = s.y0;
    if (s.y1 > r.y1) r.y1 = s.y1;
  }
  for (size_t i = 0; i < (size_t)W * H; ++i)
    if (shapeOf[i]) shapeOf[i] = FindSeparatorRoot(shapeOf[i]);

  for (uint32_t x = 0; x < W; ++x) separatorShapeStart[x] = 0;
  for (uint32_t i = 1; i <= count; ++i) {
    SeparatorShape& s = shapes[i];
    if (s.parent != i) {
      s.n = 0;  // part of another
      continue;
    }
    s.next = separatorShapeStart[s.x0];
    separatorShapeStart[s.x0] = i;
  }
  return count;
}

static uint32_t SeparatorShapeHeight(const SeparatorShape& s) {
  return (uint32_t)(s.y1 - s.y0) + 1;
}

// Do two glyphs stand in one line of text? They do when they have the same
// shade, start in the same row and end in the same row. A large font is drawn
// with a row more or less here and there, and a glyph that a separator touches
// ends where the separator does.
static bool InOneLineOfText(const SeparatorShape& a, const SeparatorShape& b) {
  if (a.shade != b.shade) return false;
  const uint32_t ha = SeparatorShapeHeight(a), hb = SeparatorShapeHeight(b);
  const uint32_t lower = std::min(ha, hb);
  if (lower < kSeparatorMinGlyphHeight) return false;
  const uint32_t top = a.y0 < b.y0 ? b.y0 - a.y0 : a.y0 - b.y0;
  const uint32_t bottom = a.y1 < b.y1 ? b.y1 - a.y1 : a.y1 - b.y1;
  return top <= lower / 8 && bottom <= std::max(1u, lower / 4);
}

static uint32_t DetectSeparators(uint32_t W, uint32_t H) {
  // Not needed on a real machine with line doubling for better performance.
  if (is_real_machine()) return 0;
  if (!separatorMask || !mySerum.frame32) return 0;
  if (!separatorRowCount || !separatorDescends) return 0;
  if (!separatorShapes || !separatorShapeOf || !separatorShapeStart) return 0;
  memset(separatorMask, 0, (size_t)W * H);
  separatorPixelCount = 0;
  if (!separatorTextFrame || !sdDynaLayerMap) return 0;

  // Only lit dynamic content is considered.
  //
  // This filter exists for one thing: a comma in a score fusing with the digit
  // beside it, and scores are dynamic. Everything else it looked at was a
  // liability. Dithered artwork carries a colour a few pixels to a row, and at
  // that size the tests below are decided by noise -- one frame of an
  // animation reads as having a descender and the next does not, so marks
  // flicker on artwork that never moved. GoldenEye is dense dithered artwork
  // with no dynamic content whatsoever, and 440 of its frame pairs changed a
  // mark on a pixel that had not changed.
  //
  // A colorization whose score is static rather than dynamic keeps its fused
  // comma. That is the conservative direction: missing a separator costs one
  // pixel of a comma, marking the wrong thing costs stability everywhere.
  // Grouped by the ROM's shade, not by the colour the palette gave it.
  //
  // Everything below asks shape questions -- where is the bottom line, which
  // columns hang under it, how wide is the run -- and the ROM frame is where
  // the shape is. The colorized plane is not: a gradient score font draws each
  // of its rows in a different colour, so one colour is a thin band scattered
  // across the glyphs and its column groups are a few columns wide however
  // plainly the thing is text. On spagb_100 frame 38 that split the score's
  // two commas, which are the same three pixels drawn twice, into groups
  // holding nine glyph bottoms and four: the first was recognized, the second
  // was not, and which of them survived came down to the value on the display.
  //
  // The shade collapses the gradient back into one glyph, and it separates
  // text from dithered artwork better than the colour does -- text is drawn at
  // one shade, dithering mixes several.
  //
  // Falls back to the colour when no ROM frame is in scope, which is only the
  // case outside a colorize call.
  uint16_t* const textFrame = separatorTextFrame;
  const uint8_t* const rom = UpscaleRomFrame();
  bool anyText = false;
  {
    const size_t px = (size_t)W * H;
    for (size_t i = 0; i < px; ++i) {
      const uint16_t c =
          sdDynaLayerMap[i] ? (rom ? (uint16_t)rom[i] : mySerum.frame32[i]) : 0;
      textFrame[i] = c;
      if (c) anyText = true;
    }
  }
  if (!anyText) return 0;
  const uint16_t* f = textFrame;

  // Every separator is judged in the line of text it belongs to, and in nothing
  // else.
  //
  // What decides is counted per row: where the line of glyph bottoms is, and
  // what hangs below it. Taken over more than the line, other content in the
  // same columns takes part in it. That was the case here twice. Counted across
  // the full width, an animation on one side moved the bottom line of static
  // text on the other. Counted over the full height of a group of columns, the
  // commas of a score that did not change were found in one frame and not in
  // the next: on spagb_100, when a countdown under the score had a pixel in the
  // row of the comma's tail or right below it, and when a ring grew across the
  // score in its shade. Keeping a separator once it was found does not help
  // there, as it was not found in the first of the two frames.
  //
  // So the shapes come first, and a line is the glyphs that stand side by side
  // on the same rows (InOneLineOfText()). Something else can only take part in
  // it by touching a glyph, and then that glyph leaves the line, not the line
  // its place. A divider beside a score is no part of it either: im_185ve
  // frames 506 and 507 show the same "4,076,760" beside the same divider, which
  // is dynamic content in one of them only, and both commas are found in both.
  SeparatorShape* const shapes = separatorShapes;
  const uint32_t* const shapeOf = separatorShapeOf;
  const uint32_t nshapes = FindSeparatorShapes(f, W, H);
  for (uint32_t i = 1; i <= nshapes; ++i) {
    const SeparatorShape& a = shapes[i];
    if (!a.n || SeparatorShapeHeight(a) < kSeparatorMinGlyphHeight) continue;
    const uint32_t last =
        std::min(W - 1, (uint32_t)a.x1 + 1 +
                            SeparatorShapeHeight(a) * kSeparatorGapMultiple);
    for (uint32_t x = a.x0; x <= last; ++x)
      for (uint32_t k = separatorShapeStart[x]; k; k = shapes[k].next)
        if (k != i && InOneLineOfText(a, shapes[k])) JoinSeparatorShapes(i, k);
  }

  // A root is the first shape of its line, and the others follow it in order.
  for (uint32_t i = nshapes; i > 0; --i) {
    if (!shapes[i].n) continue;
    const uint32_t root = FindSeparatorRoot(i);
    if (root == i) continue;
    shapes[i].inLine = shapes[root].inLine;
    shapes[root].inLine = i;
  }

  uint32_t found = 0;
  // What this frame decided, so it can be carried into the next one.
  static RememberedSeparator carried[kSeparatorMaxRemembered];
  uint32_t ncarried = 0;
  for (uint32_t line = 1; line <= nshapes; ++line) {
    // A glyph on its own is no line of text, and neither is anything flatter.
    if (!shapes[line].n || shapes[line].parent != line || !shapes[line].inLine)
      continue;
    const uint16_t color = shapes[line].shade;
    uint32_t g0 = W, g1 = 0, r0 = H, r1 = 0, total = 0, glyphs = 0;
    const auto take = [&](uint32_t i) {
      SeparatorShape& s = shapes[i];
      s.line = line;
      total += s.n;
      glyphs++;
      g0 = std::min(g0, (uint32_t)s.x0);
      g1 = std::max(g1, (uint32_t)s.x1);
      r0 = std::min(r0, (uint32_t)s.y0);
      r1 = std::max(r1, (uint32_t)s.y1);
    };
    for (uint32_t i = line; i; i = shapes[i].inLine) take(i);
    if (glyphs < kSeparatorMinGlyphs || total < kSeparatorMinBaseline) continue;
    // The separators that touch no glyph: a small shape between the glyphs that
    // shares a row with them.
    {
      const uint32_t x0 = g0, x1 = g1, y0 = r0, y1 = r1;
      for (uint32_t x = x0; x <= x1; ++x)
        for (uint32_t k = separatorShapeStart[x]; k; k = shapes[k].next) {
          const SeparatorShape& s = shapes[k];
          if (s.line == line || s.shade != color) continue;
          if (s.n > kSeparatorMaxComponent || s.x1 - s.x0 + 1 > 2) continue;
          if (s.y0 > y1 || s.y1 < y0) continue;
          take(k);
        }
    }

    const auto inLine = [&](uint32_t x, uint32_t y) {
      const uint32_t i = shapeOf[(size_t)y * W + x];
      return i && shapes[i].line == line;
    };
    uint32_t* const groupRow = separatorRowCount;
    for (uint32_t y = r0; y <= r1; ++y) {
      uint32_t n = 0;
      for (uint32_t x = g0; x <= g1; ++x)
        if (inLine(x, y)) n++;
      groupRow[y] = n;
    }

    // The bottom line: the lowest row that carries enough pixels to be a
    // row of glyph bottoms, with far fewer in the row below it. That is
    // what a descender row looks like: a comma or two against a row of
    // glyph bottoms.
    //
    // Comparing neighbouring rows rather than each row against the line's
    // peak matters for stability. The peak moves whenever anything in the
    // line is occluded -- a ball crossing "BALL SAVE" hides part of the
    // text, the peak drops, the bottom line moves up, and rows that are
    // really glyph bottoms start looking like descenders. The marks then
    // flicker on and off as the object passes, in text whose own pixels
    // never changed. A ratio between adjacent rows moves with both rows
    // at once, so it stays put.
    //
    // A separator hangs no further below the line than its own height, so the
    // search ends there. How tall it may be scales with the line: a comma is
    // roughly a quarter of the text height, so a tall font draws a taller one.
    const uint32_t maxRise = std::max(1u, (r1 - r0 + 1) / 4);
    uint32_t baseline = r1;
    for (uint32_t y = r1; y > r0 && r1 - y <= maxRise; --y)
      if (groupRow[y - 1] >= kSeparatorMinBaseline &&
          groupRow[y] * 3 <= groupRow[y - 1]) {
        baseline = y - 1;
        break;
      }
    if (baseline == r1) continue;

    // How far above the bottom line a separator may start follows from that.
    const uint32_t highest = (baseline >= maxRise) ? baseline - maxRise : 0;
    uint8_t* const descends = separatorDescends;
    memset(descends + g0, 0, g1 - g0 + 1);
    for (uint32_t x = g0; x <= g1; ++x) {
      bool below = false;
      for (uint32_t y = baseline + 1; y <= r1; ++y)
        if (inLine(x, y)) {
          below = true;
          break;
        }
      if (!below) continue;
      uint32_t topRow = r1;
      for (uint32_t y = r0; y <= r1; ++y)
        if (inLine(x, y)) {
          topRow = y;
          break;
        }
      if (topRow >= highest) descends[x] = 1;
    }

    for (uint32_t c0 = g0; c0 <= g1; ++c0) {
      if (!descends[c0]) continue;
      uint32_t c1 = c0;
      while (c1 + 1 <= g1 && descends[c1 + 1]) c1++;
      if (c1 - c0 + 1 <= 2) {  // wider than this is not a separator
        // ...and a separator is short. Height was unbounded, so a tall
        // thin feature whose column runs below the bottom line
        // qualified as one enormous comma: the highlighted border down
        // the side of a tab on Iron Man's settings screen was marked
        // over its whole length and line doubled, which made it read as
        // blocks instead of a scaled edge.
        //
        // Judged on the whole run, not per column: dropping a single
        // column would split a run too wide to be a separator into
        // narrow pieces that then qualify, marking more rather than
        // less.
        uint32_t top = r1, bottom = r0;
        for (uint32_t x = c0; x <= c1; ++x)
          for (uint32_t y = r0; y <= r1; ++y)
            if (inLine(x, y)) {
              if (y < top) top = y;
              if (y > bottom) bottom = y;
            }
        if (bottom - top + 1 <= maxRise + 2) {
          // Take the whole separator, not just the columns that reach
          // below the bottom line. A comma's body sits ON that line, so
          // its column does not descend and was left out -- half of it
          // stamped back and half of it scaled, meeting at a corner.
          // Both halves have to be in the mask for it to be scaled as
          // one shape.
          //
          // Grown by connection rather than guessed: the pixel beside a
          // comma's tail is as often a digit as it is the comma. If the
          // shape it grows into does not fit what a separator can be,
          // it is something else -- a descender joined to its letter --
          // and only the descending columns are taken, as before.
          uint32_t comp[kSeparatorMaxComponent];
          uint32_t n = 0;
          bool tooBig = false;
          const auto push = [&](uint32_t idx) {
            for (uint32_t k = 0; k < n; ++k)
              if (comp[k] == idx) return;
            if (n == kSeparatorMaxComponent) {
              tooBig = true;
              return;
            }
            comp[n++] = idx;
          };
          for (uint32_t x = c0; x <= c1; ++x)
            for (uint32_t y = r0; y <= r1; ++y)
              if (inLine(x, y)) push((uint32_t)(y * W + x));
          for (uint32_t k = 0; k < n && !tooBig; ++k) {
            const uint32_t cx = comp[k] % W, cy = comp[k] / W;
            for (int oy = -1; oy <= 1; ++oy)
              for (int ox = -1; ox <= 1; ++ox) {
                const int32_t nx = (int32_t)cx + ox, ny = (int32_t)cy + oy;
                if (nx < 0 || ny < 0 || nx >= (int32_t)W || ny >= (int32_t)H)
                  continue;
                if (f[(size_t)ny * W + nx] == color)
                  push((uint32_t)(ny * W + nx));
              }
          }
          uint32_t cminx = W, cmaxx = 0, cminy = H, cmaxy = 0;
          for (uint32_t k = 0; k < n; ++k) {
            const uint32_t cx = comp[k] % W, cy = comp[k] / W;
            if (cx < cminx) cminx = cx;
            if (cx > cmaxx) cmaxx = cx;
            if (cy < cminy) cminy = cy;
            if (cy > cmaxy) cmaxy = cy;
          }
          const bool wholeShapeFits = !tooBig && (cmaxx - cminx + 1) <= 2 &&
                                      (cmaxy - cminy + 1) <= maxRise + 2;
          uint32_t taken[kSeparatorMaxComponent];
          uint32_t ntaken = 0;
          const auto mark = [&](uint32_t idx) {
            if (ntaken < kSeparatorMaxComponent) taken[ntaken++] = idx;
            if (separatorMask[idx]) return;
            separatorMask[idx] = 1;
            if (separatorPixelCount < kSeparatorMaxPixels)
              separatorPixels[separatorPixelCount++] = idx;
          };
          if (wholeShapeFits) {
            for (uint32_t k = 0; k < n; ++k) mark(comp[k]);
          } else {
            for (uint32_t x = c0; x <= c1; ++x)
              for (uint32_t y = r0; y <= r1; ++y)
                if (inLine(x, y)) mark((uint32_t)(y * W + x));
          }
          if (ncarried < kSeparatorMaxRemembered &&
              CaptureSeparatorWindow(f, W, H, taken, ntaken, carried[ncarried]))
            ++ncarried;
          found++;
        }
      }
      c0 = c1;
    }
  }

  // Carry the separators this frame did not find but that are demonstrably
  // still there: same pixels, same margin around them. A wipe that eats the
  // number from the top leaves both untouched for most of the animation, so
  // the commas keep the decision made while the number was still whole.
  //
  // Only ever adds. A separator this frame found on its own is already in the
  // mask, and its window was captured a moment ago from the same picture, so
  // it needs no help; one it lost is put back exactly as it was.
  //
  // One whose window changed is not marked, but stays on the list behind the
  // others, as long as there is room. What crosses a score -- a ring, a ball, a
  // spark -- covers a separator for a few frames and is still over the digits
  // beside it when it has left the separator. The picture around that one is
  // then what it was, and so is the decision.
  uint32_t nwaiting = 0;
  static RememberedSeparator waiting[kSeparatorMaxRemembered];
  for (uint32_t i = 0; i < rememberedSeparatorCount; ++i) {
    const RememberedSeparator& r = rememberedSeparators[i];
    if (!SeparatorWindowUnchanged(f, W, H, r)) {
      waiting[nwaiting++] = r;
      continue;
    }
    bool alreadyMarked = true;
    for (uint32_t k = 0; k < r.n; ++k)
      if (!separatorMask[r.px[k]]) {
        alreadyMarked = false;
        break;
      }
    if (alreadyMarked) continue;
    if (ncarried >= kSeparatorMaxRemembered) break;
    for (uint32_t k = 0; k < r.n; ++k) {
      const uint32_t idx = r.px[k];
      if (separatorMask[idx]) continue;
      separatorMask[idx] = 1;
      if (separatorPixelCount < kSeparatorMaxPixels)
        separatorPixels[separatorPixelCount++] = idx;
    }
    carried[ncarried++] = r;
    found++;
  }
  for (uint32_t i = 0; i < nwaiting && ncarried < kSeparatorMaxRemembered; ++i)
    carried[ncarried++] = waiting[i];

  rememberedSeparatorCount = ncarried;
  for (uint32_t i = 0; i < ncarried; ++i) rememberedSeparators[i] = carried[i];
  return found;
}

// Is the corner Scale2x wants to round backed by more of the same glyph?
//
// A destination pixel sits in one of the four quadrants of its source pixel,
// and Scale2x only ever chips the quadrant that points away from the glyph.
// The three source pixels behind that quadrant -- the two orthogonal
// neighbours on the far side and the diagonal between them -- carry the
// glyph's own shade exactly when it is at least two pixels thick there. That
// is the whole distinction Scale2xPreserve needs:
//
//   * A large digit's corner has that 2x2 behind it, so it rounds as reference
//     Scale2x would, matching the chamfer the font already draws at the top.
//   * Five-pixel text is one pixel per stroke, so nothing is ever behind the
//     corner and every pixel is kept -- which is what makes S, R and C legible.
//
// It compares the SHADE, not merely whether the pixel is lit. Lit-ness is only
// a good enough proxy on a ROM that draws its text on black. spagb_100 draws
// the "SUPER JACKPOT" line over artwork, one row below a solid band of shade
// 3: every corner of that five-pixel text read as backed by solid glyph, so
// none of it was protected and S, R and C eroded exactly as they do under
// reference Scale2x. The band is lit, but it is not the glyph.
//
// Testing only the diagonal, as an earlier attempt did, is not enough either:
// a diagonal stroke has a lit diagonal neighbour by definition, so small
// letters with curves were chipped anyway. Requiring both orthogonals as well
// is what tells a solid corner from a diagonal one pixel wide.
//
// Off-frame counts as not solid, so a glyph touching the edge keeps its corner.
static inline bool CornerIsSolid(const uint8_t* rom, uint32_t srcWidth,
                                 uint32_t srcHeight, uint32_t destX,
                                 uint32_t destY, size_t own) {
  // The quadrant points away from the glyph; step the opposite way.
  const int32_t bx = (destX & 1) ? -1 : 1;
  const int32_t by = (destY & 1) ? -1 : 1;
  const int32_t sx = (int32_t)(destX >> 1) + bx;
  const int32_t sy = (int32_t)(destY >> 1) + by;
  if (sx < 0 || sy < 0 || sx >= (int32_t)srcWidth || sy >= (int32_t)srcHeight)
    return false;
  const size_t behind = (size_t)sy * srcWidth + (size_t)sx;
  const uint8_t shade = rom[own];
  return rom[behind] == shade && rom[behind - (size_t)by * srcWidth] == shade &&
         rom[behind - (size_t)bx] == shade;
}

// Anything that writes the extra plane other than the upscale makes it stop
// being a pure function of frame32, so a later frame with a matching picture
// must derive it again instead of keeping what is there. Call this from every
// such writer -- HD sprite art, the monochrome fallback, scene blanking.
static inline void ExtraPlaneNoLongerDerived(void) {
  lastUpscaledSdValid = false;
}

// The planes no longer hold the frame that was last reported, so the next
// frame that matches that record must still be announced -- otherwise the
// caller would be told nothing changed while the display holds something else
// entirely, such as the black a finished scene left behind.
static inline void ReportedOutputNoLongerOnDisplay(void) {
  lastReportedOutputValid = false;
}

// Derive the 64p output plane from the already composited 32p plane.
//
// Used when the caller requested 64p output but the matched frame carries no
// extra-resolution content. Rather than handing the caller a 32p frame and
// letting it scale (which made a colorization look different on every host),
// libserum performs the upscale itself with the algorithm the author selected.
//
// The 64p plane is kept a pure function of the current 32p plane: it is
// re-derived after every color rotation rather than rotated on its own. That is
// deliberate. Scale2x decides each destination pixel by comparing neighboring
// *colors*, so a rotation that changes those colors also changes the edges the
// algorithm detects. Carrying a fixed per-pixel rotation plane into the 64p
// output would freeze the edge topology as it was before the rotation and drift
// away from what scaling the rotated frame produces. Re-deriving matches what a
// downstream scaler would show, which is the whole point of moving the upscale
// in here.
//
// Consequently the 64p rotation plane is neutralized; the 32p plane is the only
// thing that rotates, and Serum_ApplyRotationsv2() re-derives afterwards.
static void UpscaleOriginalPlaneIntoExtra(bool propagateModifiedElements,
                                          bool onlyCoveredPixels = false,
                                          const uint16_t* srcBounds = nullptr) {
  if (!mySerum.frame32 || !mySerum.frame64) return;

  const uint32_t srcWidth = g_serumData.fwidth;
  const uint32_t srcHeight = g_serumData.fheight;
  const uint32_t dstWidth = srcWidth * 2;
  const uint32_t dstHeight = srcHeight * 2;
  // Guard on the ALLOCATED width, not mySerum.width64. width64 is cleared at
  // the start of every frame and only set by whichever path rendered something,
  // so on a frame carrying no extra content it is still zero here -- and
  // testing it made this function return without upscaling, without setting
  // FLAG_RETURNED_64P_FRAME_OK, and so without a 64p frame for the caller.
  // Hosts then fell back to scaling the 32p output themselves with whatever
  // algorithm they were configured for, which is the exact outcome this path
  // exists to prevent.
  if (allocatedPlaneWidth64 != dstWidth) return;

  const FrameUtil::ScalingAlgorithm algorithm = RuntimeScalingAlgorithm();
  const bool propagateModified = propagateModifiedElements &&
                                 mySerum.modifiedelements32 &&
                                 mySerum.modifiedelements64;

  // respectCoverage: composite only the pixels the scaled layer owns, leaving
  // the natively rendered HD content standing everywhere else. When the frame
  // has no HD statics the mask covers everything, so this is exactly the
  // whole-frame upscale -- one code path, not two.
  const bool respectCoverage = onlyCoveredPixels && scaledLayerCoverage;
  // Does anything else write this plane?
  //
  // Ownership exists so natively rendered HD content can stand where the layer
  // does not own a pixel. With no such content this composite is the only
  // writer, and skipping a pixel leaves it holding the previous frame -- which
  // is what rounding a corner into an unowned neighbour started doing. The HD
  // pass clears extraPlaneIsDerived and sets the flag; a sprite compositing
  // afterwards sees the flag set either way, so both are needed to tell the two
  // apart.
  const bool hdContentStands =
      (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) && !extraPlaneIsDerived;
  const bool coverageProtectsHd = respectCoverage && hdContentStands;
  // Only for the preserving algorithm, and only while a ROM frame of the same
  // geometry is in scope. Plain Scale2x must stay bit-identical to reference.
  const uint8_t* const rom = UpscaleRomFrame();
  const bool protectLitSource =
      algorithm == FrameUtil::ScalingAlgorithm::Scale2xPreserve && rom != NULL;
  // Which algorithm libframeutil is asked to select with.
  //
  // Its own Scale2xPreserve judges "unlit" on the output colour and decides
  // before this code ever sees the pixel: it returns the centre whenever the
  // neighbour it would have taken is colour zero, so src == own and the corner
  // test below never runs. That silently reinstated the blocky corners on every
  // glyph sitting on black -- 325 of spagb_100's 364 solid corners, and all 174
  // of im_185ve's. Where the ROM frame is in scope libserum applies the
  // preserving rule itself, better informed and able to tell a corner worth
  // rounding from a one-pixel stroke, so ask for plain Scale2x and decide here.
  // It is also the cheaper selection.
  const FrameUtil::ScalingAlgorithm selectionAlgorithm =
      protectLitSource ? FrameUtil::ScalingAlgorithm::Scale2x : algorithm;

  // Take thousands separators out of the picture before scaling; see
  // DetectSeparators().
  //
  // The mask is derived on demand and reused until something writes to the 32p
  // plane, which is what MarkScaledLayer() invalidates. Sprite compositing
  // invokes this again per sprite to keep z-order, so without the cache the
  // whole-frame mask was rebuilt for every sprite -- more than the upscale it
  // was serving -- and with an unconditional cache a separator drawn by a
  // sprite would have been missed.
  //
  // Selecting on a copy with the separators removed means the digits have
  // nothing adjacent to bridge to, and they are stamped back afterwards at
  // their exact shape.
  const uint16_t* selectSource = mySerum.frame32;
  uint32_t separatorsFound = 0;
  if (separatorMask && separatorFreeFrame) {
    if (!separatorMaskValid) {
      separatorMaskCount = DetectSeparators(srcWidth, srcHeight);
      separatorMaskValid = true;
    }
    separatorsFound = separatorMaskCount;
    if (separatorsFound) {
      const size_t px = (size_t)srcWidth * srcHeight;
      memcpy(separatorFreeFrame, mySerum.frame32, px * sizeof(uint16_t));
      for (size_t i = 0; i < px; ++i)
        if (separatorMask[i]) separatorFreeFrame[i] = 0;
      selectSource = separatorFreeFrame;
    }
  }

  // Optional source-space bounds {x0,y0,x1,y1} inclusive, expanded by one
  // source pixel because Scale2x can pull a neighbour into a destination pixel
  // whose own centre lies outside the region.
  uint32_t y0 = 0, y1 = dstHeight - 1, x0 = 0, x1 = dstWidth - 1;
  if (srcBounds) {
    const uint32_t bx0 = srcBounds[0] > 0 ? srcBounds[0] - 1 : 0;
    const uint32_t by0 = srcBounds[1] > 0 ? srcBounds[1] - 1 : 0;
    const uint32_t bx1 =
        srcBounds[2] + 1 < srcWidth ? srcBounds[2] + 1 : srcWidth - 1;
    const uint32_t by1 =
        srcBounds[3] + 1 < srcHeight ? srcBounds[3] + 1 : srcHeight - 1;
    x0 = bx0 * 2;
    y0 = by0 * 2;
    x1 = bx1 * 2 + 1;
    y1 = by1 * 2 + 1;
  }

  // CompositeLineDoubled() does a line-doubling composite completely or not
  // at all; if not, the loop below does it. The bounds always hold whole
  // source pixels: they are built from them above.
  bool lineDoubled = false;
  if (selectionAlgorithm == FrameUtil::ScalingAlgorithm::LineDoubling) {
    serum_accel::LineDoubleComposite job;
    job.srcWidth = srcWidth;
    job.x0 = x0;
    job.y0 = y0;
    job.x1 = x1;
    job.y1 = y1;
    job.srcColours = mySerum.frame32;
    job.dstColours = mySerum.frame64;
    job.srcCoverage = coverageProtectsHd ? scaledLayerCoverage : NULL;
    job.srcLayers = respectCoverage && sdDynaLayerMap && hdDynaLayerMap
                        ? sdDynaLayerMap
                        : NULL;
    job.dstLayers = hdDynaLayerMap;
    job.srcRotations =
        mySerum.rotationsinframe64 ? mySerum.rotationsinframe32 : NULL;
    job.dstRotations = mySerum.rotationsinframe64;
    job.srcModified = propagateModified ? mySerum.modifiedelements32 : NULL;
    job.dstModified = mySerum.modifiedelements64;
    lineDoubled = serum_accel::CompositeLineDoubled(job);
  }

  // A background behind the game's content: the content selects on a picture
  // where the background is nothing, the background's own pixels on its
  // colours (see upscaleBackgroundMask). Per pixel, as the source differs. A
  // separator taken out of the picture is nothing as well.
  const bool backgroundBehind = upscaleRomOverride != NULL && !lineDoubled;
  if (backgroundBehind) {
    const size_t px = (size_t)srcWidth * srcHeight;
    for (size_t i = 0; i < px; ++i)
      upscaleBackgroundFreeFrame[i] =
          upscaleBackgroundMask[i] || (separatorsFound && separatorMask[i])
              ? 0u
              : (uint32_t)mySerum.frame32[i] + 1u;
  }

  // Whole-frame upscales take the indices in one vectorizable pass, behind a
  // background once for each of the two pictures. A bounded one (a sprite
  // region) stays per pixel: it touches too few pixels to pay for a full-plane
  // derivation.
  const uint32_t* indexPlane = NULL;
  const uint32_t* backgroundFreeIndexPlane = NULL;
  if (!lineDoubled && !srcBounds && upscaleIndexPlane) {
    FrameUtil::Helper::SelectUpscaled2xSourceIndices(
        upscaleIndexPlane, selectSource, srcWidth, srcHeight,
        selectionAlgorithm);
    indexPlane = upscaleIndexPlane;
    if (backgroundBehind && upscaleBackgroundFreeIndexPlane) {
      FrameUtil::Helper::SelectUpscaled2xSourceIndices(
          upscaleBackgroundFreeIndexPlane, upscaleBackgroundFreeFrame, srcWidth,
          srcHeight, selectionAlgorithm);
      backgroundFreeIndexPlane = upscaleBackgroundFreeIndexPlane;
    }
  }
  // The source index for a destination pixel, on one of the two pictures.
  const auto selectOn = [&](bool backgroundFree, uint32_t x, uint32_t y) {
    if (backgroundFree) {
      return backgroundFreeIndexPlane
                 ? backgroundFreeIndexPlane[(size_t)y * dstWidth + x]
                 : FrameUtil::Helper::SelectUpscaled2xSourceIndex(
                       upscaleBackgroundFreeFrame, srcWidth, srcHeight, x, y,
                       selectionAlgorithm);
    }
    return indexPlane ? indexPlane[(size_t)y * dstWidth + x]
                      : FrameUtil::Helper::SelectUpscaled2xSourceIndex(
                            selectSource, srcWidth, srcHeight, x, y,
                            selectionAlgorithm);
  };
  const bool fillsInnerCorners =
      coverageProtectsHd && backgroundBehind && upscaleFillMarked &&
      upscaleFillColour && upscaleFillUnderlay && upscaleFillUnderlayRotation;

  for (uint32_t y = y0; !lineDoubled && y <= y1; y++) {
    // Index of the source pixel this destination row belongs to. Both the
    // coverage test and the preserve guard want it, so it is formed once per
    // row and advanced by a shift rather than multiplied per pixel.
    const size_t ownRow = (size_t)(y >> 1) * srcWidth;
    const size_t dstRow = (size_t)y * dstWidth;
    for (uint32_t x = x0; x <= x1; x++) {
      const size_t own = ownRow + (x >> 1);
      // The layer paints only destination pixels it owns.
      //
      // Gating on the SELECTED source alone was not enough: where the
      // selection reached back inside the layer from a destination whose own
      // source sits outside it, the layer painted over natively rendered HD
      // content. A dynamic zone with a bright edge bled a high-resolution
      // pixel into whatever was drawn beside it -- the highlighted tab border
      // leaking into the letter next to it on Iron Man's settings screen.
      // Upscaling the whole frame at once, as an editor does, cannot do this
      // because there is no layer to be outside of.
      //
      // The background is not such content. Scaled on black, the layer fills
      // the inner corners of its diagonals with destination pixels whose own
      // source is the background, and put on the background those pixels are
      // the layer's (see upscaleFillMarked).
      if (coverageProtectsHd && scaledLayerCoverage[own] == 0) {
        if (!fillsInnerCorners || !upscaleBackgroundMask[own]) continue;
        const size_t dst = dstRow + x;
        const uint32_t fill = selectOn(true, x, y);
        if (fill == FrameUtil::Helper::kUpscaleSourceOutside ||
            scaledLayerCoverage[fill] == 0 || upscaleBackgroundMask[fill] ||
            upscaleBackgroundFreeFrame[fill] == 0) {
          // No fill here, or no longer: what the HD plane held comes back,
          // unless something drew over the fill since.
          if (upscaleFillMarked[dst]) {
            if (mySerum.frame64[dst] == upscaleFillColour[dst]) {
              mySerum.frame64[dst] = upscaleFillUnderlay[dst];
              if (hdDynaLayerMap) hdDynaLayerMap[dst] = 0;
              if (mySerum.rotationsinframe64) {
                mySerum.rotationsinframe64[dst * 2] =
                    upscaleFillUnderlayRotation[dst * 2];
                mySerum.rotationsinframe64[dst * 2 + 1] =
                    upscaleFillUnderlayRotation[dst * 2 + 1];
              }
            }
            upscaleFillMarked[dst] = 0;
          }
          continue;
        }
        if (!upscaleFillMarked[dst]) {
          upscaleFillMarked[dst] = 1;
          upscaleFillUnderlay[dst] = mySerum.frame64[dst];
          upscaleFillUnderlayRotation[dst * 2] =
              mySerum.rotationsinframe64 ? mySerum.rotationsinframe64[dst * 2]
                                         : 0xffff;
          upscaleFillUnderlayRotation[dst * 2 + 1] =
              mySerum.rotationsinframe64
                  ? mySerum.rotationsinframe64[dst * 2 + 1]
                  : 0xffff;
        }
        upscaleFillColour[dst] = mySerum.frame32[fill];
        mySerum.frame64[dst] = mySerum.frame32[fill];
        if (sdDynaLayerMap && hdDynaLayerMap)
          hdDynaLayerMap[dst] = sdDynaLayerMap[fill];
        if (mySerum.rotationsinframe64 && mySerum.rotationsinframe32) {
          mySerum.rotationsinframe64[dst * 2] =
              mySerum.rotationsinframe32[fill * 2];
          mySerum.rotationsinframe64[dst * 2 + 1] =
              mySerum.rotationsinframe32[fill * 2 + 1];
        }
        continue;
      }
      // Always select on the COLOUR, never on an ownership-tagged key: the
      // scaled layer must round its edges exactly as a whole-frame upscale of
      // the same picture would, and tagging ownership into the comparison
      // changes those decisions along every layer boundary. frame32 is a
      // complete picture here -- see sdRendersStatics. In front of a
      // background the picture is the game's content on black.
      uint32_t src =
          selectOn(backgroundBehind && !upscaleBackgroundMask[own], x, y);
      // Outside the frame: black, and no index to read the parallel planes
      // from. Where HD content stands the layer simply does not paint. Where
      // nothing else writes this plane it has to paint the black, or the pixel
      // keeps the previous frame -- a whole-frame upscale puts black here, and
      // this composite has to agree with it.
      if (src == FrameUtil::Helper::kUpscaleSourceOutside) {
        if (coverageProtectsHd) continue;
        const uint32_t outsideDst = y * dstWidth + x;
        mySerum.frame64[outsideDst] = 0;
        if (hdDynaLayerMap) hdDynaLayerMap[outsideDst] = 0;
        if (mySerum.rotationsinframe64) {
          mySerum.rotationsinframe64[outsideDst * 2] = 0xffff;
          mySerum.rotationsinframe64[outsideDst * 2 + 1] = 0xffff;
        }
        if (propagateModified) mySerum.modifiedelements64[outsideDst] = 0;
        continue;
      }
      // Scale2xPreserve, judged on the ROM rather than on the output colour.
      // See romFrameForUpscale: the library-side rule can only recognize an
      // unlit neighbour when the palette paints it black, so text on a
      // coloured background silently loses the protection. Here the source
      // frame is still in scope and says plainly which pixels the ROM lit.
      //
      // Protecting every lit pixel is too much, though: rounding a convex
      // corner IS replacing one lit pixel with an unlit neighbour, so blanket
      // protection leaves large digits square at the bottom while the font's
      // own chamfer still tapers the top. What separates the two cases is
      // whether the glyph is solid BEHIND the corner -- see CornerIsSolid().
      if (protectLitSource && src != own && rom[own] && !rom[src] &&
          !CornerIsSolid(rom, srcWidth, srcHeight, x, y, own))
        src = (uint32_t)own;
      // Coverage decides only what is painted. Where the selection lands on a
      // pixel the layer does not own, the natively rendered HD content stands.
      //
      // Unless there is no HD content there to stand. An author who puts a
      // dynamic zone over artwork leaves the HD frame black underneath it --
      // the zone is what covers that area, so there is nothing to draw -- and
      // yielding to that black puts a speck along every edge the scaler
      // rounds outwards. bdk_294 frame 689 draws its "30" in a zone whose HD
      // frame is black across the whole footprint, and the specks landed
      // around the sprite. Keep the layer's own pixel there: the rounding is
      // lost at that one pixel, which is what a square edge against the
      // artwork looks like, and nothing else changes where the HD frame does
      // hold content.
      //
      // Not where the selection lands on a pixel the background shows, though:
      // black there or not is the background's. Behind a background scene the
      // plane holds the scene's picture of the step, or the output of the step
      // before, and that changes from step to step. The corner rounds to the
      // background, as it does on black (see upscaleBackgroundMask).
      if (coverageProtectsHd && scaledLayerCoverage[src] == 0 &&
          backgroundBehind && upscaleBackgroundMask[src])
        continue;
      if (coverageProtectsHd && scaledLayerCoverage[src] == 0) {
        // A bounded pass is a sprite compositing its own region. What stands
        // there is not authored HD content but this plane's own earlier
        // output for the picture BEFORE the sprite drew -- the ROM's white
        // digits under a sprite that replaces them -- so yielding to it keeps
        // stale pixels around the sprite's rounded edges.
        if (!srcBounds && mySerum.frame64[(size_t)y * dstWidth + x] != 0)
          continue;
        src = (uint32_t)own;
      }
      const uint32_t dst = y * dstWidth + x;
      mySerum.frame64[dst] = mySerum.frame32[src];
      if (respectCoverage && sdDynaLayerMap && hdDynaLayerMap) {
        hdDynaLayerMap[dst] = sdDynaLayerMap[src];
      }
      if (mySerum.rotationsinframe64 && mySerum.rotationsinframe32) {
        // Carry each pixel's rotation entry through the same source selection
        // as its colour, so Serum_Rotate() animates the upscaled plane in
        // place. The selection is frozen at colorize time: Scale2x could in
        // principle pick a different neighbour once a rotation changes the
        // colours it compares, but that needs a rotating colour to become equal
        // to one of its neighbours -- which colorizations avoid, since a
        // rotation that momentarily matches its surroundings would read as the
        // background rotating. Freezing the geometry is the deliberate choice.
        mySerum.rotationsinframe64[dst * 2] =
            mySerum.rotationsinframe32[src * 2];
        mySerum.rotationsinframe64[dst * 2 + 1] =
            mySerum.rotationsinframe32[src * 2 + 1];
      }
      if (propagateModified) {
        mySerum.modifiedelements64[dst] = mySerum.modifiedelements32[src];
      }
    }
  }

  // Put the separators back by scaling them BY THEMSELVES.
  //
  // Line doubling them was what kept them from bridging to a digit, and it also
  // squared off the separator's own shape: a comma is a body of one or two
  // pixels with its tail one row down and one column across, and the diagonal
  // between those is exactly what the scaler is for. Stamping it flat left the
  // two halves meeting at a corner while every glyph beside it was smoothed.
  //
  // Scaling a picture that holds nothing but the separators keeps both: there
  // is no digit in it to bridge to, and the separator's own diagonal rounds.
  // Nothing of it is lost either -- an isolated stroke has matching neighbours
  // on one axis, which is Scale2x's own condition for leaving a pixel alone --
  // so this only ever adds the corner pixels that line doubling omitted.
  if (separatorsFound && separatorOnlyFrame &&
      separatorPixelCount <= kSeparatorMaxPixels) {
    for (uint32_t k = 0; k < separatorPixelCount; ++k)
      separatorOnlyFrame[separatorPixels[k]] =
          mySerum.frame32[separatorPixels[k]];
    // A destination a step outside the separator's own block can still be one
    // of the corner pixels, so each marked pixel is painted together with the
    // four source pixels around it. Only those four: the scaler picks the
    // centre or one of its orthogonal neighbours, so a source touching the
    // separator only at a corner can never resolve to it.
    static const int8_t kAroundX[5] = {0, -1, 1, 0, 0};
    static const int8_t kAroundY[5] = {0, 0, 0, -1, 1};
    for (uint32_t k = 0; k < separatorPixelCount; ++k) {
      const uint32_t sx = separatorPixels[k] % srcWidth;
      const uint32_t sy = separatorPixels[k] / srcWidth;
      for (int around = 0; around < 5; ++around) {
        const int32_t nxi = (int32_t)sx + kAroundX[around];
        const int32_t nyi = (int32_t)sy + kAroundY[around];
        if (nxi < 0 || nyi < 0 || nxi >= (int32_t)srcWidth ||
            nyi >= (int32_t)srcHeight)
          continue;
        const uint32_t nx = (uint32_t)nxi, ny = (uint32_t)nyi;
        {
          {
            for (uint32_t dy = 0; dy < 2; ++dy)
              for (uint32_t dx = 0; dx < 2; ++dx) {
                const uint32_t px2 = nx * 2 + dx, py2 = ny * 2 + dy;
                if (px2 < x0 || px2 > x1 || py2 < y0 || py2 > y1) continue;
                const uint32_t src =
                    FrameUtil::Helper::SelectUpscaled2xSourceIndex(
                        separatorOnlyFrame, srcWidth, srcHeight, px2, py2,
                        selectionAlgorithm);
                if (src == FrameUtil::Helper::kUpscaleSourceOutside) continue;
                if (!separatorOnlyFrame[src]) continue;
                if (coverageProtectsHd && scaledLayerCoverage[src] == 0)
                  continue;
                const uint32_t dst = py2 * dstWidth + px2;
                mySerum.frame64[dst] = separatorOnlyFrame[src];
                // Carry the dyna layer so GenerateExtraPlaneShadows() still
                // gives the separator its shadow, and gives it the shape that
                // was actually drawn rather than the square one.
                if (respectCoverage && sdDynaLayerMap && hdDynaLayerMap)
                  hdDynaLayerMap[dst] = sdDynaLayerMap[src];
                if (mySerum.rotationsinframe64 && mySerum.rotationsinframe32) {
                  mySerum.rotationsinframe64[dst * 2] =
                      mySerum.rotationsinframe32[src * 2];
                  mySerum.rotationsinframe64[dst * 2 + 1] =
                      mySerum.rotationsinframe32[src * 2 + 1];
                }
              }
          }
        }
      }
    }
    for (uint32_t k = 0; k < separatorPixelCount; ++k)
      separatorOnlyFrame[separatorPixels[k]] = 0;
  }

  masterPlaneWidth32 = srcWidth;

  // Compositing over natively rendered HD content: that content keeps its own
  // rotation entries, and the plane is not a pure derivative of frame32, so
  // the re-derive-after-rotation path must not claim it. The HD pass has
  // already advertised the plane, so there is nothing further to do.
  //
  // Without HD content there is no HD pass, and this composite is what
  // produced the plane -- it has to advertise it here. Leaving that to a
  // later stage is not equivalent: GenerateExtraPlaneShadows() runs
  // immediately after this and is gated on the flag, so the dynamic shadows
  // were silently skipped and shadow-offset had nothing to act on.
  if (respectCoverage && (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK)) return;

  extraPlaneIsDerived = true;
  mySerum.flags |= FLAG_RETURNED_64P_FRAME_OK;
  mySerum.width64 = dstWidth;

  // The original plane was rendered as the upscale source. Only advertise it
  // if the caller actually asked for it, so a 64p-only client is not tempted
  // to pick the 32p frame up.
  if (!originalPlaneRequestedByCaller) {
    mySerum.flags &= ~FLAG_RETURNED_32P_FRAME_OK;
    mySerum.width32 = 0;
  }
}

static uint32_t OriginalPlaneWidth(void) {
  return mySerum.width32 ? mySerum.width32 : masterPlaneWidth32;
}

// Generate dynamic shadows directly on the extra plane, from the UPSCALED
// dynamic content.
//
// Generating them at original resolution and letting them ride through the
// upscale gets the geometry wrong twice over. The shadow's own outline is
// rounded independently of the glyph's, so the two do not line up; and a
// one-pixel original-resolution shadow becomes a two-pixel one, which on a
// tight glyph such as "8" closes the gap between its loops. Deriving the
// shadow here, from the finished shape, cannot disagree with that shape --
// and the offset becomes an explicit choice rather than a side effect of
// scaling. Marks an extra-plane pixel this pass has painted as shadow, so a
// later shadow does not overwrite it -- the first shadow wins, as at SD.
// Chosen outside the range of any layer entry, which are stored as layer + 1.
static const uint8_t kShadowClaimed = 0xff;

static void GenerateExtraPlaneShadows(uint32_t IDfound) {
  if (!hdDynaLayerMap || !mySerum.frame64) return;
  const uint8_t* shadowDir = g_serumData.dynashadowsdir[IDfound];
  const uint16_t* shadowCol = g_serumData.dynashadowscol[IDfound];
  if (!shadowDir) return;
  // A frame can carry the arrays with every direction cleared, which is most
  // of them. Checking the handful of layer entries costs nothing next to
  // walking the whole extra plane to discover the same thing.
  {
    bool anyDir = false;
    for (int l = 0; l < MAX_DYNA_SETS_PER_FRAME_V2 && !anyDir; ++l) {
      if (shadowDir[l]) anyDir = true;
    }
    if (!anyDir) return;
  }

  const uint32_t w = g_serumData.fwidth * 2;
  const uint32_t h = g_serumData.fheight * 2;
  if (mySerum.width64 != w) return;

  const int steps =
      (shadowOffsetModeRuntime == SERUM_SHADOW_OFFSET_PROPORTIONAL) ? 2 : 1;
  static const int8_t kNeighborDx[8] = {-1, 0, 1, 1, 1, 0, -1, -1};
  static const int8_t kNeighborDy[8] = {-1, -1, -1, 0, 1, 1, 1, 0};

  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const uint8_t entry = hdDynaLayerMap[y * w + x];
      if (entry == 0) continue;  // not lit dynamic content
      // A pixel this pass has already claimed as shadow. It is not a layer,
      // and reading it as one indexed 254 entries into the table: the
      // direction bits and the colour both came back as whatever happened to
      // follow it in memory, so shadows cast further shadows in colours no
      // one chose. The claim marker has to be skipped, not decoded.
      if (entry == kShadowClaimed) continue;
      const uint8_t layer = (uint8_t)(entry - 1);
      // MAX_DYNA_SETS_PER_FRAME_V2, which is what these tables are read with.
      // MAX_DYNA_4COLS_PER_FRAME is the old v1 limit and half the size, so
      // bounding on it silently dropped every layer from 16 up: a
      // colorization using more than sixteen dynamic colour sets got its
      // shadows at original resolution, where CheckDynaShadow() has no such
      // bound, and none on the extra plane.
      if (layer >= MAX_DYNA_SETS_PER_FRAME_V2) continue;
      const uint8_t dirs = shadowDir[layer];
      const uint16_t colour = shadowCol ? shadowCol[layer] : 0;
      if (dirs == 0) continue;

      for (uint8_t bit = 0; bit < 8; ++bit) {
        if ((dirs & (1u << bit)) == 0) continue;
        for (int k = 1; k <= steps; ++k) {
          const int32_t nx = (int32_t)x + kNeighborDx[bit] * k;
          const int32_t ny = (int32_t)y + kNeighborDy[bit] * k;
          if (nx < 0 || ny < 0 || nx >= (int32_t)w || ny >= (int32_t)h)
            continue;
          const uint32_t n = (uint32_t)ny * w + (uint32_t)nx;
          // Never overwrite lit dynamic content, and let the first shadow
          // win, matching the original-resolution behaviour. Non-zero covers
          // both a layer entry and a pixel already claimed as shadow.
          if (hdDynaLayerMap[n] != 0) continue;
          mySerum.frame64[n] = colour;
          hdDynaLayerMap[n] = kShadowClaimed;
          if (mySerum.rotationsinframe64) {
            mySerum.rotationsinframe64[n * 2] = 0xffff;
            mySerum.rotationsinframe64[n * 2 + 1] = 0xffff;
          }
        }
      }
    }
  }
}

// Paint the recorded original-resolution shadows into the 32p plane.
//
// Runs after the upscale, so the picture the extra plane was built from never
// contained them -- that is the whole point of recording them. It runs whether
// or not the caller asked for the 32p plane: the sprites that draw next each
// composite their own region out of this plane, see Colorize_Framev2().
//
// sdDynaLayerMap decides what a shadow may not cover: a pixel that turned out
// to be lit dynamic content keeps the content. Painting in place got that
// from the raster order, since the glyph was written after the shadow; here
// the whole frame is known, which is the same answer.
//
// Not isdynapix: the extra-plane pass clears and refills that same array, so
// by the time this runs it no longer describes the original plane.
// sdDynaLayerMap is written beside it for exactly the lit dynamic pixels and
// is not reused. Writing to the 32p plane normally invalidates the separator
// mask, but not here: DetectSeparators() reads the plane only where
// sdDynaLayerMap is set, and this writes only where it is not. The two never
// touch the same pixel, so a sprite compositing afterwards can keep using the
// mask it already has.
static void ReplayOriginalPlaneShadows(void) {
  if (!sdShadowClaimAny) return;
  if (!sdShadowClaim || !sdShadowColour || !mySerum.frame32) return;
  if (!sdDynaLayerMap) return;
  const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight;
  for (size_t i = 0; i < px; ++i) {
    if (!sdShadowClaim[i]) continue;
    if (sdDynaLayerMap[i]) continue;
    mySerum.frame32[i] = sdShadowColour[i];
    // A shadow is a flat colour and takes no part in a rotation. Painting in
    // place left whatever the static pass had put here, which could still
    // name a rotation slot.
    if (mySerum.rotationsinframe32) {
      mySerum.rotationsinframe32[i * 2] = 0xffff;
      mySerum.rotationsinframe32[i * 2 + 1] = 0xffff;
    }
  }
}

// Composite one sprite's contribution to the scaled layer, bounded to the
// region it touched. Done per sprite rather than once after the whole sprite
// loop so that z-order is preserved exactly: each sprite's scaled pixels land
// before its own HD art and before any later sprite draws over them.
static void CompositeSpriteScaledLayer(uint16_t frx, uint16_t fry, uint16_t wid,
                                       uint16_t hei) {
  if (!upscaleExtraFromOriginal) return;
  if (!scaledLayerHasCoverage) return;
  if (!(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK)) return;
  if (wid == 0 || hei == 0) return;
  const uint16_t bounds[4] = {frx, fry, (uint16_t)(frx + wid - 1),
                              (uint16_t)(fry + hei - 1)};
  // The sprite lands in the extra plane after the frame composite, so the
  // plane stops being the upscale of the frame's own 32p picture -- the one
  // lastUpscaledSdCrc was taken from, before any sprite drew. A later frame
  // with that same picture must derive the plane again, or the sprite stays
  // where it was after it has moved or gone. The same reason HD sprite art
  // gives in Colorize_Spritev2().
  ExtraPlaneNoLongerDerived();
  UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true, bounds);
}

// True when the extra plane is the higher-resolution one, so original
// resolution values have to be upscaled into it. This is the branch condition
// at the render sites and keeps the historical `tl = tj / 2 * fwidth + ti /
// 2` mapping for any geometry.
static inline bool ExtraPlaneNeedsUpscaling(void) {
  return g_serumData.fheight_extra > g_serumData.fheight;
}

// True when the extra plane is exactly twice the original plane in both axes.
// Used by the sites that keep a generic non-2x scaling fallback, to decide
// whether SampleUpscaled2x() applies at all. It must NOT be used to gate the
// algorithm selection itself: the whole-frame upscale runs when there is no
// extra plane, where this is false by definition.
static inline bool IsExactDoubleExtraPlane(void) {
  return g_serumData.fwidth_extra == g_serumData.fwidth * 2 &&
         g_serumData.fheight_extra == g_serumData.fheight * 2;
}

static inline uint16_t GetSceneBackgroundPixel(uint16_t x, uint16_t y,
                                               uint16_t targetWidth,
                                               uint16_t targetHeight) {
  if (sceneBackgroundWidth == 0 || sceneBackgroundHeight == 0 ||
      targetWidth == 0 || targetHeight == 0) {
    return 0;
  }

  if (sceneBackgroundWidth == targetWidth &&
      sceneBackgroundHeight == targetHeight) {
    return sceneBackgroundFrame[(uint32_t)y * targetWidth + x];
  }

  if (targetWidth == sceneBackgroundWidth * 2 &&
      targetHeight == sceneBackgroundHeight * 2) {
    return SampleUpscaled2x(sceneBackgroundFrame, sceneBackgroundWidth,
                            sceneBackgroundHeight, x, y);
  }

  const uint32_t sourceX = (uint32_t)x * sceneBackgroundWidth / targetWidth;
  const uint32_t sourceY = (uint32_t)y * sceneBackgroundHeight / targetHeight;
  return sceneBackgroundFrame[sourceY * sceneBackgroundWidth + sourceX];
}

uint32_t max(uint32_t v1, uint32_t v2) {
  if (v1 > v2) return v1;
  return v2;
}

uint32_t min(uint32_t v1, uint32_t v2) {
  if (v1 < v2) return v1;
  return v2;
}

long serum_file_length;

static bool SaveConcentrateTo(const std::string& concentratePath);
static void EncodeSceneFrameDifferences(void);

// Writes the cROMc of the loaded colorization (Serum_ConcentrateFromSource()).
static bool SaveConcentrateTo(const std::string& concentratePath) {
  if (!cromloaded || is_real_machine()) return false;
  // A save always produces the current concentrate format, no matter which
  // version the in-memory model was loaded from. This has to happen before
  // BuildFrameLookupVectors() because derived lookup generation is gated on
  // the concentrate version.
  g_serumData.concentrateFileVersion = SERUM_CONCENTRATE_VERSION;
  if (g_serumData.sceneGenerator && g_serumData.sceneGenerator->isActive()) {
    g_serumData.sceneGenerator->setDepth(g_serumData.nocolors == 16 ? 4 : 2);
  }
  BuildFrameLookupVectors();
  EncodeSceneFrameDifferences();

  return g_serumData.SaveToFile(concentratePath.c_str());
}

// Each frame of a scene group after the first is stored as the difference to
// the frame before it in the group, on each plane where that makes the stored
// frames smaller and both have the plane. The values read back are the same.
static void EncodeSceneFrameDifferences(void) {
  // (scene ID, group) -> frame index -> frame ID, from the keys of
  // MakeSceneTripletKey().
  std::map<uint32_t, std::map<uint16_t, uint32_t>> groups;
  for (const auto& entry : g_serumData.sceneFrameIdByTriplet) {
    groups[static_cast<uint32_t>(entry.first >> 16)]
          [static_cast<uint16_t>(entry.first & 0xffff)] = entry.second;
  }
  // (frame, the frame before it) for each plane, in playback order.
  std::vector<std::pair<uint32_t, uint32_t>> original, extra;
  for (const auto& group : groups) {
    const std::map<uint16_t, uint32_t>& frames = group.second;
    for (auto it = frames.begin(); it != frames.end(); ++it) {
      const auto next = std::next(it);
      if (next == frames.end() || next->first != it->first + 1) continue;
      const uint32_t base = it->second;
      const uint32_t frame = next->second;
      if (frame >= g_serumData.nframes || base >= g_serumData.nframes) continue;
      original.emplace_back(frame, base);
      if (g_serumData.isextraframe.hasData(frame) &&
          g_serumData.isextraframe.hasData(base)) {
        extra.emplace_back(frame, base);
      }
    }
  }
  g_serumData.cframes_v2.storeAsDifferences(original);
  g_serumData.cframes_v2_extra.storeAsDifferences(extra);
}

// Allocate the per-frame working buffers the v2 render path needs.
//
// One function because there are two load paths -- the concentrate reader and
// the source an authoring tool hands over -- and they must not drift: a path
// that does not allocate separatorTextFrame leaves the thousands-separator
// filter inert (DetectSeparators() returns 0 the moment it is NULL), one
// without upscaleIndexPlane makes every upscale fall back to per-pixel source
// selection.
//
// Returns false if any allocation failed; the caller frees and gives up.
static bool AllocateFrameWorkBuffers(void) {
  const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight;
  // Sprite detection works on the ROM frame, so its shape copy is sized by
  // that frame. Everything else here belongs to the scaled layer and is sized
  // by the original plane it is rendered at.
  frameshape = (uint8_t*)malloc(NativeFramePixels());
  scaledLayerCoverage = (uint8_t*)malloc(px);
  frameLayerCoverage = (uint8_t*)malloc(px);
  separatorMask = (uint8_t*)malloc(px);
  separatorFreeFrame = (uint16_t*)malloc(px * sizeof(uint16_t));
  // Zeroed and kept that way: each use clears what it wrote.
  separatorOnlyFrame = (uint16_t*)calloc(px, sizeof(uint16_t));
  separatorRowCount = (uint32_t*)malloc(g_serumData.fheight * sizeof(uint32_t));
  separatorDescends = (uint8_t*)malloc(g_serumData.fwidth);
  // No two pixels that touch start a shape each, so half the pixels would do.
  separatorShapes = (SeparatorShape*)malloc((px + 1) * sizeof(SeparatorShape));
  separatorShapeOf = (uint32_t*)malloc(px * sizeof(uint32_t));
  separatorShapeStart =
      (uint32_t*)malloc(g_serumData.fwidth * sizeof(uint32_t));
  separatorTextFrame = (uint16_t*)malloc(px * sizeof(uint16_t));
  upscaleIndexPlane = (uint32_t*)malloc(px * 4 * sizeof(uint32_t));
  upscaleBackgroundFreeIndexPlane =
      (uint32_t*)malloc(px * 4 * sizeof(uint32_t));
  upscaleFillMarked = (uint8_t*)calloc(px * 4, 1);
  upscaleFillColour = (uint16_t*)malloc(px * 4 * sizeof(uint16_t));
  upscaleFillUnderlay = (uint16_t*)malloc(px * 4 * sizeof(uint16_t));
  upscaleFillUnderlayRotation = (uint16_t*)malloc(px * 8 * sizeof(uint16_t));
  // Zeroed, not just allocated: the separator filter reads sdDynaLayerMap to
  // tell dynamic content from artwork, and it is only cleared per frame once
  // a layer-mode render begins. Before that it would be reading whatever the
  // allocator handed back.
  sdDynaLayerMap = (uint8_t*)calloc(px, 1);
  sdShadowColour = (uint16_t*)calloc(px, sizeof(uint16_t));
  sdShadowClaim = (uint8_t*)calloc(px, 1);
  hdDynaLayerMap = (uint8_t*)calloc(px * 4, 1);
  return frameshape && scaledLayerCoverage && frameLayerCoverage &&
         separatorMask && separatorFreeFrame && separatorRowCount &&
         separatorDescends && separatorShapes && separatorShapeOf &&
         separatorShapeStart && separatorTextFrame && separatorOnlyFrame &&
         upscaleIndexPlane && upscaleBackgroundFreeIndexPlane &&
         upscaleFillMarked && upscaleFillColour && upscaleFillUnderlay &&
         upscaleFillUnderlayRotation && sdDynaLayerMap && sdShadowColour &&
         sdShadowClaim && hdDynaLayerMap;
}

static Serum_Frame_Struc* Serum_LoadConcentratePrepared(
    const uint8_t runtimeFlags) {
  // Update mySerum structure
  mySerum.SerumVersion = g_serumData.SerumVersion;
  mySerum.flags = runtimeFlags;
  mySerum.nocolors = g_serumData.nocolors;

  if (!ValidateLoadedGeometry(g_serumData.SerumVersion == SERUM_V2, "cROMc") ||
      !ValidateNativeGeometry("cROMc")) {
    Log("Failed to vaildate cROMc geometry.");
    enabled = false;
    return NULL;
  }

  {
    const char* debugSpriteId = std::getenv("SERUM_DEBUG_SPRITE_ID");
    if (debugSpriteId && debugSpriteId[0] != '\0') {
      char* endPtr = nullptr;
      unsigned long parsed = std::strtoul(debugSpriteId, &endPtr, 0);
      if (endPtr != debugSpriteId && *endPtr == '\0') {
        g_serumData.DebugLogSpriteDynamicSidecarState(
            "post-load-prepared", static_cast<uint32_t>(parsed));
      }
    }
  }

  // Set requested frame types
  isoriginalrequested = false;
  isextrarequested = false;
  isoriginalfallbackrequested = false;
  mySerum.width32 = 0;
  mySerum.width64 = 0;

  if (SERUM_V2 == g_serumData.SerumVersion) {
    ConfigureRequestedOutputMode(runtimeFlags);
    if (Allocate32OutputPlane(runtimeFlags)) {
      mySerum.width32 = (g_serumData.fheight == 32) ? g_serumData.fwidth
                                                    : g_serumData.fwidth_extra;
      mySerum.frame32 =
          (uint16_t*)malloc(32 * mySerum.width32 * sizeof(uint16_t));
      mySerum.rotations32 = (uint16_t*)malloc(
          MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
      mySerum.rotationsinframe32 =
          (uint16_t*)malloc(2 * 32 * mySerum.width32 * sizeof(uint16_t));
      if (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS)
        mySerum.modifiedelements32 = (uint8_t*)malloc(32 * mySerum.width32);
    }

    if (Allocate64OutputPlane(runtimeFlags)) {
      mySerum.width64 = (g_serumData.fheight == 64) ? g_serumData.fwidth
                                                    : g_serumData.fwidth_extra;
      if (mySerum.width64 == 0 && upscaleExtraFromOriginal) {
        mySerum.width64 = g_serumData.fwidth * 2;
      }
      allocatedPlaneWidth64 = mySerum.width64;
      mySerum.frame64 =
          (uint16_t*)malloc(64 * mySerum.width64 * sizeof(uint16_t));
      mySerum.rotations64 = (uint16_t*)malloc(
          MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
      mySerum.rotationsinframe64 =
          (uint16_t*)malloc(2 * 64 * mySerum.width64 * sizeof(uint16_t));
      if (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS)
        mySerum.modifiedelements64 = (uint8_t*)malloc(64 * mySerum.width64);
    }

    if (isextrarequested) {
      if (g_serumData.concentrateFileVersion >= 6) {
        if (g_serumData.hasAnyExtraFrame) {
          mySerum.flags |= FLAG_RETURNED_EXTRA_AVAILABLE;
        }
      } else {
        for (uint32_t ti = 0; ti < g_serumData.nframes; ti++) {
          if (g_serumData.isextraframe[ti][0] > 0) {
            mySerum.flags |= FLAG_RETURNED_EXTRA_AVAILABLE;
            break;
          }
        }
      }
    }

    if (!AllocateFrameWorkBuffers()) {
      Serum_free();
      enabled = false;
      return NULL;
    }
  } else {
    // Serum v1 colorizations (64 colors per frame) are no longer played.
    Log("Serum v%d colorizations are not supported", g_serumData.SerumVersion);
    Serum_free();
    enabled = false;
    return NULL;
  }

  if (g_serumData.concentrateFileVersion >= 6) {
    mySerum.ntriggers = g_serumData.publicTriggerCount;
  } else {
    mySerum.ntriggers = 0;
    for (uint32_t ti = 0; ti < g_serumData.nframes; ti++) {
      // Every trigger ID greater than PUP_TRIGGER_MAX_THRESHOLD is an
      // internal trigger for rotation scenes and must not be communicated to
      // the PUP Player.
      if (g_serumData.triggerIDs[ti][0] < PUP_TRIGGER_MAX_THRESHOLD)
        mySerum.ntriggers++;
    }
  }

  // Allocate framechecked array
  framechecked = (bool*)malloc(sizeof(bool) * g_serumData.nframes);
  if (!framechecked) {
    Serum_free();
    enabled = false;
    return NULL;
  }

  Full_Reset_ColorRotations();
  cromloaded = true;
  enabled = true;

  return &mySerum;
}

static void LogLoadedColorizationSource(const std::string& path,
                                        bool loadedFromConcentrate) {
  if (loadedFromConcentrate) {
    Log("Loaded %s (Serum v%d, concentrate v%d)", path.c_str(),
        g_serumData.SerumVersion, g_serumData.concentrateFileVersion);
  } else {
    Log("Loaded %s (Serum v%d)", path.c_str(), g_serumData.SerumVersion);
  }
}

Serum_Frame_Struc* Serum_LoadConcentrate(const char* filename,
                                         const uint8_t loadFlags,
                                         const uint8_t runtimeFlags) {
  const bool loadTimingEnabled = IsLoadTimingEnabled();
  const auto totalStart = loadTimingEnabled
                              ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point{};

  const auto fileLoadStart = loadTimingEnabled
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
  if (!g_serumData.LoadFromFile(filename, loadFlags)) return NULL;
  const auto fileLoadEnd = loadTimingEnabled
                               ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};

  const auto preparedStart = loadTimingEnabled
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
  Serum_Frame_Struc* result = Serum_LoadConcentratePrepared(runtimeFlags);
  const auto preparedEnd = loadTimingEnabled
                               ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};

  if (loadTimingEnabled) {
    Log("Perf load concentrate: total=%.3fms fileLoad=%.3fms prepared=%.3fms "
        "path=%s",
        DurationMs(totalStart, preparedEnd),
        DurationMs(fileLoadStart, fileLoadEnd),
        DurationMs(preparedStart, preparedEnd), filename);
  }

  return result;
}

// After the header: which planes are rendered and the buffers for them.
// False (with everything freed) when an allocation fails.
static bool PrepareV2Planes(const uint8_t loadFlags, const uint8_t runtimeFlags,
                            bool& loadExtraDataRequested) {
  // Only now: which planes are rendered, whether libserum upscales, and which
  // request needs the extra-plane data all depend on whether the ROM frame is
  // 256x64.
  ConfigureRequestedOutputMode(runtimeFlags);
  loadExtraDataRequested = IsExtra32Requested(loadFlags) ||
                           IsExtra64Requested(loadFlags) ||
                           NativePlaneRequested(loadFlags);

  if (!AllocateFrameWorkBuffers()) {
    Serum_free();
    enabled = false;
    return false;
  }

  if (Allocate32OutputPlane(runtimeFlags)) {
    mySerum.width32 = (g_serumData.fheight == 32) ? g_serumData.fwidth
                                                  : g_serumData.fwidth_extra;
    mySerum.frame32 =
        (uint16_t*)malloc(32 * mySerum.width32 * sizeof(uint16_t));
    mySerum.rotations32 = (uint16_t*)malloc(
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
    mySerum.rotationsinframe32 =
        (uint16_t*)malloc(2 * 32 * mySerum.width32 * sizeof(uint16_t));
    if (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS)
      mySerum.modifiedelements32 = (uint8_t*)malloc(32 * mySerum.width32);
    if (!mySerum.frame32 || !mySerum.rotations32 ||
        !mySerum.rotationsinframe32 ||
        (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS &&
         !mySerum.modifiedelements32)) {
      Serum_free();
      enabled = false;
      return false;
    }
  }
  if (Allocate64OutputPlane(runtimeFlags)) {
    mySerum.width64 = (g_serumData.fheight == 64) ? g_serumData.fwidth
                                                  : g_serumData.fwidth_extra;
    if (mySerum.width64 == 0 && upscaleExtraFromOriginal) {
      // No authored extra plane at all; the 64p output is produced purely by
      // upscaling the original plane.
      mySerum.width64 = g_serumData.fwidth * 2;
    }
    allocatedPlaneWidth64 = mySerum.width64;
    mySerum.frame64 =
        (uint16_t*)malloc(64 * mySerum.width64 * sizeof(uint16_t));
    mySerum.rotations64 = (uint16_t*)malloc(
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
    mySerum.rotationsinframe64 =
        (uint16_t*)malloc(2 * 64 * mySerum.width64 * sizeof(uint16_t));
    if (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS)
      mySerum.modifiedelements64 = (uint8_t*)malloc(64 * mySerum.width64);
    if (!mySerum.frame64 || !mySerum.rotations64 ||
        !mySerum.rotationsinframe64 ||
        (runtimeFlags & FLAG_REQUEST_FILL_MODIFIED_ELEMENTS &&
         !mySerum.modifiedelements64)) {
      Serum_free();
      enabled = false;
      return false;
    }
  }

  return true;
}

// Block inputs of ReadV2Blocks(). Both store every element with
// SparseVector::storeElement(), so a colorization built from a source is the
// one a cROM of the same data loads.
struct SourceBlockInput {
  const Serum_Colorization_Source& source;

  template <typename T, typename U = T>
  void block(Serum_Block block, SparseVector<T>& vector, size_t elementSize,
             uint32_t count, SparseVector<U>* parent = nullptr) {
    vector.beginElements(elementSize, count);
    std::vector<T> element(elementSize);
    for (uint32_t i = 0; i < count; ++i) {
      std::fill(element.begin(), element.end(), T{});
      source.fill(source.userData, block, i, element.data(),
                  elementSize * sizeof(T));
      vector.storeElement(i, element.data(), elementSize, parent);
    }
  }
};

// The blocks of a v2 colorization, in cROM order, from a cROM (CromBlockInput)
// or an authoring tool's source (SourceBlockInput). formatVersion 0 has 8-bit
// sprite IDs in LEGACY_SPRITES_PER_FRAME slots; sizeheader says which of the
// later blocks there are.
template <typename Input>
static void ReadV2Blocks(Input& input, uint32_t formatVersion,
                         uint32_t spritesPerFrame, uint32_t sizeheader,
                         bool loadExtraDataRequested) {
  input.block(SERUM_BLOCK_FRAME_HASH, g_serumData.hashcodes, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_SHAPE_MODE, g_serumData.shapecompmode, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_MASK_ID, g_serumData.compmaskID, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_COMPARISON_MASK, g_serumData.compmasks,
              NativeFramePixels(), g_serumData.ncompmasks);
  input.block(SERUM_BLOCK_FRAME_HAS_EXTRA, g_serumData.isextraframe, 1,
              g_serumData.nframes);
  if (loadExtraDataRequested) {
    for (uint32_t ti = 0; ti < g_serumData.nframes; ti++) {
      if (g_serumData.isextraframe[ti][0] > 0) {
        mySerum.flags |= FLAG_RETURNED_EXTRA_AVAILABLE;
        break;
      }
    }
  } else
    g_serumData.isextraframe.clearIndex();
  input.block(SERUM_BLOCK_FRAME_COLORS, g_serumData.cframes_v2,
              g_serumData.fwidth * g_serumData.fheight, g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_COLORS_EXTRA, g_serumData.cframes_v2_extra,
              g_serumData.fwidth_extra * g_serumData.fheight_extra,
              g_serumData.nframes, &g_serumData.isextraframe);
  input.block(SERUM_BLOCK_FRAME_DYNAMIC_MASK, g_serumData.dynamasks,
              g_serumData.fwidth * g_serumData.fheight, g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_DYNAMIC_MASK_EXTRA, g_serumData.dynamasks_extra,
              g_serumData.fwidth_extra * g_serumData.fheight_extra,
              g_serumData.nframes, &g_serumData.isextraframe);
  input.block(SERUM_BLOCK_FRAME_DYNAMIC_COLORS, g_serumData.dyna4cols_v2,
              MAX_DYNA_SETS_PER_FRAME_V2 * g_serumData.nocolors,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_DYNAMIC_COLORS_EXTRA,
              g_serumData.dyna4cols_v2_extra,
              MAX_DYNA_SETS_PER_FRAME_V2 * g_serumData.nocolors,
              g_serumData.nframes, &g_serumData.isextraframe);
  input.block(SERUM_BLOCK_SPRITE_HAS_EXTRA, g_serumData.isextrasprite, 1,
              g_serumData.nsprites);
  if (!loadExtraDataRequested) g_serumData.isextrasprite.clearIndex();
  if (formatVersion >= 1) {
    input.block(SERUM_BLOCK_FRAME_SPRITES, g_serumData.framesprites,
                spritesPerFrame, g_serumData.nframes);
  } else {
    SparseVector<uint8_t> legacy(255);
    input.block(SERUM_BLOCK_FRAME_SPRITES, legacy, LEGACY_SPRITES_PER_FRAME,
                g_serumData.nframes);
    g_serumData.WidenFrameSprites(legacy);
  }
  input.block(SERUM_BLOCK_SPRITE_ORIGINAL, g_serumData.spriteoriginal,
              MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites);
  input.block(SERUM_BLOCK_SPRITE_COLORS, g_serumData.spritecolored,
              MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites);
  input.block(SERUM_BLOCK_SPRITE_MASK_EXTRA, g_serumData.spritemask_extra,
              MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites,
              &g_serumData.isextrasprite);
  input.block(SERUM_BLOCK_SPRITE_COLORS_EXTRA, g_serumData.spritecolored_extra,
              MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites,
              &g_serumData.isextrasprite);
  input.block(SERUM_BLOCK_FRAME_ACTIVE, g_serumData.activeframes, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_ROTATIONS, g_serumData.colorrotations_v2,
              MAX_LENGTH_COLOR_ROTATION * MAX_COLOR_ROTATION_V2,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_ROTATIONS_EXTRA,
              g_serumData.colorrotations_v2_extra,
              MAX_LENGTH_COLOR_ROTATION * MAX_COLOR_ROTATION_V2,
              g_serumData.nframes, &g_serumData.isextraframe);
  input.block(SERUM_BLOCK_SPRITE_DETECTION_DWORDS, g_serumData.spritedetdwords,
              MAX_SPRITE_DETECT_AREAS, g_serumData.nsprites);
  input.block(SERUM_BLOCK_SPRITE_DETECTION_POSITIONS,
              g_serumData.spritedetdwordpos, MAX_SPRITE_DETECT_AREAS,
              g_serumData.nsprites);
  input.block(SERUM_BLOCK_SPRITE_DETECTION_AREAS, g_serumData.spritedetareas,
              4 * MAX_SPRITE_DETECT_AREAS, g_serumData.nsprites);
  input.block(SERUM_BLOCK_FRAME_TRIGGER, g_serumData.triggerIDs, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_SPRITE_BOUNDS, g_serumData.framespriteBB,
              spritesPerFrame * 4, g_serumData.nframes,
              &g_serumData.framesprites);
  input.block(SERUM_BLOCK_BACKGROUND_HAS_EXTRA, g_serumData.isextrabackground,
              1, g_serumData.nbackgrounds);
  if (!loadExtraDataRequested) g_serumData.isextrabackground.clearIndex();
  input.block(SERUM_BLOCK_BACKGROUND_COLORS, g_serumData.backgroundframes_v2,
              g_serumData.fwidth * g_serumData.fheight,
              g_serumData.nbackgrounds);
  input.block(SERUM_BLOCK_BACKGROUND_COLORS_EXTRA,
              g_serumData.backgroundframes_v2_extra,
              g_serumData.fwidth_extra * g_serumData.fheight_extra,
              g_serumData.nbackgrounds, &g_serumData.isextrabackground);
  input.block(SERUM_BLOCK_FRAME_BACKGROUND_ID, g_serumData.backgroundIDs, 1,
              g_serumData.nframes);
  input.block(SERUM_BLOCK_FRAME_BACKGROUND_MASK, g_serumData.backgroundmask,
              g_serumData.fwidth * g_serumData.fheight, g_serumData.nframes,
              &g_serumData.backgroundIDs);
  input.block(SERUM_BLOCK_FRAME_BACKGROUND_MASK_EXTRA,
              g_serumData.backgroundmask_extra,
              g_serumData.fwidth_extra * g_serumData.fheight_extra,
              g_serumData.nframes, &g_serumData.backgroundIDs);

  if (sizeheader >= 15 * sizeof(uint32_t)) {
    input.block(SERUM_BLOCK_FRAME_SHADOW_DIRECTIONS, g_serumData.dynashadowsdir,
                MAX_DYNA_SETS_PER_FRAME_V2, g_serumData.nframes);
    input.block(SERUM_BLOCK_FRAME_SHADOW_COLORS, g_serumData.dynashadowscol,
                MAX_DYNA_SETS_PER_FRAME_V2, g_serumData.nframes);
    input.block(SERUM_BLOCK_FRAME_SHADOW_DIRECTIONS_EXTRA,
                g_serumData.dynashadowsdir_extra, MAX_DYNA_SETS_PER_FRAME_V2,
                g_serumData.nframes, &g_serumData.isextraframe);
    input.block(SERUM_BLOCK_FRAME_SHADOW_COLORS_EXTRA,
                g_serumData.dynashadowscol_extra, MAX_DYNA_SETS_PER_FRAME_V2,
                g_serumData.nframes, &g_serumData.isextraframe);
  } else {
    g_serumData.dynashadowsdir.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
    g_serumData.dynashadowscol.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
    g_serumData.dynashadowsdir_extra.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
    g_serumData.dynashadowscol_extra.reserve(MAX_DYNA_SETS_PER_FRAME_V2);
  }

  if (sizeheader >= 18 * sizeof(uint32_t)) {
    input.block(SERUM_BLOCK_SPRITE_DYNAMIC_COLORS, g_serumData.dynasprite4cols,
                MAX_DYNA_SETS_PER_SPRITE * g_serumData.nocolors,
                g_serumData.nsprites);
    input.block(SERUM_BLOCK_SPRITE_DYNAMIC_COLORS_EXTRA,
                g_serumData.dynasprite4cols_extra,
                MAX_DYNA_SETS_PER_SPRITE * g_serumData.nocolors,
                g_serumData.nsprites, &g_serumData.isextraframe);
    input.block(SERUM_BLOCK_SPRITE_DYNAMIC_MASK, g_serumData.dynaspritemasks,
                MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites);
    input.block(SERUM_BLOCK_SPRITE_DYNAMIC_MASK_EXTRA,
                g_serumData.dynaspritemasks_extra,
                MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT, g_serumData.nsprites,
                &g_serumData.isextraframe);
  } else {
    g_serumData.dynasprite4cols.reserve(MAX_DYNA_SETS_PER_SPRITE *
                                        g_serumData.nocolors);
    g_serumData.dynasprite4cols_extra.reserve(MAX_DYNA_SETS_PER_SPRITE *
                                              g_serumData.nocolors);
    g_serumData.dynaspritemasks.reserve(MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT);
    g_serumData.dynaspritemasks_extra.reserve(MAX_SPRITE_WIDTH *
                                              MAX_SPRITE_HEIGHT);
  }

  if (sizeheader >= 19 * sizeof(uint32_t)) {
    input.block(SERUM_BLOCK_SPRITE_SHAPE_MODE, g_serumData.sprshapemode, 1,
                g_serumData.nsprites);
    for (uint32_t i = 0; i < g_serumData.nsprites; i++) {
      if (g_serumData.sprshapemode[i][0] > 0) {
        for (uint32_t j = 0; j < MAX_SPRITE_DETECT_AREAS; j++) {
          uint32_t detdwords = g_serumData.spritedetdwords[i][j];
          if ((detdwords & 0xFF000000) > 0)
            detdwords = (detdwords & 0x00FFFFFF) | 0x01000000;
          if ((detdwords & 0x00FF0000) > 0)
            detdwords = (detdwords & 0xFF00FFFF) | 0x00010000;
          if ((detdwords & 0x0000FF00) > 0)
            detdwords = (detdwords & 0xFFFF00FF) | 0x00000100;
          if ((detdwords & 0x000000FF) > 0)
            detdwords = (detdwords & 0xFFFFFF00) | 0x00000001;
          g_serumData.spritedetdwords[i][j] = detdwords;
        }
        for (uint32_t j = 0; j < MAX_SPRITE_WIDTH * MAX_SPRITE_HEIGHT; j++) {
          if (g_serumData.spriteoriginal[i][j] > 0 &&
              g_serumData.spriteoriginal[i][j] != 255)
            g_serumData.spriteoriginal[i][j] = 1;
        }
      }
    }
  } else {
    g_serumData.sprshapemode.reserve(g_serumData.nsprites);
  }
}

// After the blocks and the settings: what every v2 load derives from them.
static bool FrameHasNoTrigger(uint32_t frameId) {
  return g_serumData.triggerIDs[frameId][0] == 0xffffffff &&
         g_serumData.pupTriggerIDs[frameId][0] == 0xffffffff &&
         g_serumData.monochromeTriggerIDs[frameId][0] == 0xffffffff;
}

static Serum_Frame_Struc* FinishV2Load() {
  g_serumData.BuildPackingSidecarsAndNormalize();
  if (!g_serumData.frameTriggersFromColorization) {
    g_serumData.SplitFrameTriggers();
  }

  mySerum.ntriggers = 0;
  uint32_t framespos = g_serumData.nframes / 2;
  uint32_t framesspace = g_serumData.nframes - framespos;
  uint32_t framescount = (framesspace + 9) / 10;

  if (framescount > 0) {
    std::vector<uint32_t> candidates;
    candidates.reserve(framesspace);
    for (uint32_t ti = framespos; ti < g_serumData.nframes; ++ti) {
      if (FrameHasNoTrigger(ti)) {
        candidates.push_back(ti);
      }
    }

    if (!candidates.empty()) {
      std::mt19937 rng(0xC0DE1234);
      std::shuffle(candidates.begin(), candidates.end(), rng);
      std::uniform_int_distribution<uint32_t> triggerDist(65433u, 0xfffffffeu);

      uint32_t toAssign = std::min<uint32_t>(framescount, candidates.size());
      for (uint32_t i = 0; i < toAssign; ++i) {
        uint32_t triggerValue = triggerDist(rng);
        g_serumData.monochromeTriggerIDs.set(candidates[i], &triggerValue, 1);
      }

      for (uint32_t offset = 0; (framespos + offset) < g_serumData.nframes;
           ++offset) {
        uint32_t idx = framespos + offset;
        if (FrameHasNoTrigger(idx)) {
          uint32_t triggerValue = triggerDist(rng);
          g_serumData.monochromeTriggerIDs.set(idx, &triggerValue, 1);
          break;
        }
      }
    }
  }
  for (uint32_t ti = 0; ti < g_serumData.nframes; ti++) {
    if (g_serumData.pupTriggerIDs[ti][0] < PUP_TRIGGER_MAX_THRESHOLD)
      mySerum.ntriggers++;
  }
  framechecked = (bool*)malloc(sizeof(bool) * g_serumData.nframes);
  if (!framechecked) {
    Serum_free();
    enabled = false;
    return NULL;
  }

  mySerum.SerumVersion = g_serumData.SerumVersion = SERUM_V2;

  Full_Reset_ColorRotations();
  cromloaded = true;

  enabled = true;
  return &mySerum;
}

// Parts of the load sequence shared by Serum_Load() and
// Serum_LoadFromSource(), defined after them.
static void BeginColorizationLoad();
static void RequestBothPlanesByDefault(const bool forceLoadFlags,
                                       uint8_t& loadFlags,
                                       uint8_t& runtimeFlags);
static void FinishColorizationLoad(
    const bool loadedFromConcentrate, const bool sceneDataUpdatedFromCsv,
    const std::chrono::steady_clock::time_point loadTotalStart,
    const double csvUpdateMs, const double cromcLoadMs, const double rawLoadMs,
    const double cromcReloadMs);

SERUM_API Serum_Frame_Struc* Serum_Load(const char* const altcolorpath,
                                        const char* const romname,
                                        uint8_t flags) {
  SERUM_API_GUARD_START("Serum_Load")
  const bool realMachine = is_real_machine();
  const bool forceLoadFlags = (flags & FLAG_REQUEST_FORCE) != 0;
  uint8_t runtimeFlags = flags | (realMachine ? FLAG_REQUEST_64P_FRAMES : 0);
  uint8_t loadFlags = runtimeFlags;
  Serum_free();
  g_profileLoadTimes = IsEnvFlagEnabled("SERUM_PROFILE_LOAD_TIMES");
  const auto loadTotalStart = g_profileLoadTimes
                                  ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
  BeginColorizationLoad();

  std::string pathbuf = std::string(altcolorpath);
  if (pathbuf.empty() || (pathbuf.back() != '\\' && pathbuf.back() != '/'))
    pathbuf += '/';
  pathbuf += romname;
  pathbuf += '/';

  Log("Searching colorization file for %s in %s", romname, pathbuf.c_str());
  double cromcLoadMs = 0.0;

  RequestBothPlanesByDefault(forceLoadFlags, loadFlags, runtimeFlags);

  // The cROMc carries the scenes and scaling settings the author's editor
  // gave it; no pup.csv or scaling.txt beside it is read.
  NoteStartupRssSample("after-file-scan");
  Serum_Frame_Struc* result = NULL;
  bool loadedFromConcentrate = false;
  std::optional<std::string> pFoundFile;
  if (!realMachine) {
    pFoundFile =
        find_case_insensitive_file(pathbuf, std::string(romname) + ".cROMc");

    if (pFoundFile) {
      Log("Found %s", pFoundFile->c_str());
      NoteStartupRssSample("before-cromc-load");
      const auto stageStart = g_profileLoadTimes
                                  ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
      result =
          Serum_LoadConcentrate(pFoundFile->c_str(), loadFlags, runtimeFlags);
      if (g_profileLoadTimes) {
        cromcLoadMs += DurationMs(stageStart, std::chrono::steady_clock::now());
      }
      loadedFromConcentrate = (result != NULL);
      if (result) {
        NoteStartupRssSample("after-cromc-load");
        LogLoadedColorizationSource(*pFoundFile, true);
      } else {
        Log("Failed to load %s", pFoundFile->c_str());
      }
    }
  } else {
    pFoundFile =
        find_case_insensitive_file(pathbuf, std::string(romname) + ".cROMc");
    if (pFoundFile) {
      Log("Found %s", pFoundFile->c_str());
      NoteStartupRssSample("before-cromc-load");
      const auto stageStart = g_profileLoadTimes
                                  ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
      result =
          Serum_LoadConcentrate(pFoundFile->c_str(), loadFlags, runtimeFlags);
      if (g_profileLoadTimes) {
        cromcLoadMs += DurationMs(stageStart, std::chrono::steady_clock::now());
      }
      loadedFromConcentrate = (result != NULL);
      if (result) {
        NoteStartupRssSample("after-cromc-load");
        LogLoadedColorizationSource(*pFoundFile, true);
      } else {
        Log("Failed to load %s", pFoundFile->c_str());
      }
    }
  }

  if (!result) {
    if (realMachine) {
      Log("Real-machine mode supports only .cROMc loads for %s", romname);
      enabled = false;
      return NULL;
    }
    // Colorizations are loaded from a cROMc only. A cROM or cRZ of an earlier
    // version is named, so that a user knows why nothing is colorized.
    for (const char* extension : {".cROM", ".cRZ"}) {
      if (const std::optional<std::string> raw = find_case_insensitive_file(
              pathbuf, std::string(romname) + extension)) {
        Log("%s is not loaded: only a .cROMc is, as the colorization's author "
            "provides it",
            raw->c_str());
      }
    }
    enabled = false;
    return NULL;
  }
  if (result && g_serumData.sceneGenerator->isActive())
    g_serumData.sceneGenerator->setDepth(result->nocolors == 16 ? 4 : 2);
  if (result) {
    FinishColorizationLoad(loadedFromConcentrate, false, loadTotalStart, 0.0,
                           cromcLoadMs, 0.0, 0.0);
    // The chunks' digests from the load, if any.
    std::vector<serum_signing::Digest> loadedChunks;
    const bool chunksLoaded = serum_accel::LoadedContentDigests(loadedChunks);
    g_authenticity = serum_signing::CheckFile(
        pFoundFile->c_str(), chunksLoaded ? &loadedChunks : nullptr);
    LogColorizationText();
    LogAuthenticity();
    // A cROMc of the current version comes from an editor that signs it: one
    // without a signature had it removed, or comes from an author who does
    // not sign. Either way it loads late.
    if (g_serumData.concentrateFileVersion == SERUM_CONCENTRATE_VERSION &&
        g_authenticity.authenticity == serum_signing::Authenticity::Unsigned &&
        g_unsignedLoadDelayMs > 0) {
      Log("The colorization is not signed: loading it takes %u seconds longer",
          g_unsignedLoadDelayMs / 1000);
      g_unsignedLoadDelay(g_unsignedLoadDelayMs);
    }
    Log("Upscaling algorithm: %s (source=%s, extra plane: %s)",
        ScalingAlgorithmName(),
        g_serumData.concentrateFileVersion >= 8 ? "cROMc header" : "default",
        IsExactDoubleExtraPlane() ? "yes" : "no");
  }
  if (realMachine) {
    // Render probably not colorized ROM version and status info.
    monochromeMode = true;
  }

  return result;
  SERUM_API_GUARD_END("Serum_Load", nullptr)
}

// Fast packing (SparseVectorFastPacking()) for the duration of a load.
struct FastPackingScope {
  FastPackingScope() { SparseVectorFastPacking() = true; }
  ~FastPackingScope() { SparseVectorFastPacking() = false; }
  FastPackingScope(const FastPackingScope&) = delete;
  FastPackingScope& operator=(const FastPackingScope&) = delete;
};

// Serum_LoadFromSource(): load() reads the colorization. csvPath, when given,
// is parsed between reading it and FinishColorizationLoad(), as Serum_Load()
// parses a pup.csv beside a cROMc. No cROMc is written from this load, so it
// packs with LZ4's fast mode.
template <typename Load>
static Serum_Frame_Struc* LoadThrough(Load&& load, const char* const csvPath,
                                      uint8_t flags, const char* api) {
  const bool forceLoadFlags = (flags & FLAG_REQUEST_FORCE) != 0;
  uint8_t runtimeFlags = flags;
  uint8_t loadFlags = runtimeFlags;
  Serum_free();
  g_profileLoadTimes = IsEnvFlagEnabled("SERUM_PROFILE_LOAD_TIMES");
  const auto loadTotalStart = g_profileLoadTimes
                                  ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
  BeginColorizationLoad();
  RequestBothPlanesByDefault(forceLoadFlags, loadFlags, runtimeFlags);
  if (!forceLoadFlags) {
    // Both frame types are loaded, as for a cROMc export.
    loadFlags |= FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES;
  }

  const FastPackingScope fastPacking;
  std::string failure = "not a colorization this library can load";
  Serum_Frame_Struc* result = NULL;
  double rawLoadMs = 0.0;
  const auto rawStageStart = g_profileLoadTimes
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
  try {
    result = load(loadFlags, runtimeFlags);
  } catch (const std::exception& e) {
    result = NULL;
    failure = e.what();
  }
  if (g_profileLoadTimes) {
    rawLoadMs += DurationMs(rawStageStart, std::chrono::steady_clock::now());
  }
  if (!result) {
    Serum_free();
    enabled = false;
    Log("Failed to load the colorization (%s): %s", api, failure.c_str());
    SetLastErrorMessage("%s: %s", api, failure.c_str());
    return NULL;
  }
  Log("Loaded the colorization through %s (Serum v%d)", api,
      g_serumData.SerumVersion);
  bool sceneDataUpdatedFromCsv = false;
  double csvUpdateMs = 0.0;
  if (csvPath && csvPath[0] != '\0' && g_serumData.scenesFromColorization) {
    Log("Scenes from the colorization, %s not read", csvPath);
  } else if (csvPath && csvPath[0] != '\0' &&
             g_serumData.SerumVersion == SERUM_V2) {
    const auto csvStart = g_profileLoadTimes
                              ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point{};
    sceneDataUpdatedFromCsv = g_serumData.sceneGenerator->parseCSV(csvPath);
    if (g_profileLoadTimes) {
      csvUpdateMs += DurationMs(csvStart, std::chrono::steady_clock::now());
    }
    Log(sceneDataUpdatedFromCsv ? "Scenes read from %s"
                                : "No scenes read from %s",
        csvPath);
  }
  if (g_serumData.sceneGenerator->isActive())
    g_serumData.sceneGenerator->setDepth(result->nocolors == 16 ? 4 : 2);
  FinishColorizationLoad(false, sceneDataUpdatedFromCsv, loadTotalStart,
                         csvUpdateMs, 0.0, rawLoadMs, 0.0);
  Log("Upscaling algorithm: %s (source=%s, extra plane: %s)",
      ScalingAlgorithmName(),
      g_serumData.concentrateFileVersion >= 8 ? "cROMc header" : "default",
      IsExactDoubleExtraPlane() ? "yes" : "no");
  return result;
}

// A v2 colorization from an authoring tool's source: the header values as a
// cROM of header revision 21 and format version 1 has them, every block, and
// the settings payload.
static Serum_Frame_Struc* LoadV2FromSource(
    const Serum_Colorization_Source& source, const uint8_t loadFlags,
    const uint8_t runtimeFlags) {
  memcpy(g_serumData.rname, source.romName, sizeof(g_serumData.rname));
  g_serumData.rname[sizeof(g_serumData.rname) - 1] = '\0';
  g_serumData.fwidth = source.width;
  g_serumData.fheight = source.height;
  g_serumData.fwidth_extra = source.widthExtra;
  g_serumData.fheight_extra = source.heightExtra;
  isoriginalrequested = false;
  isextrarequested = false;
  isoriginalfallbackrequested = false;
  mySerum.width32 = 0;
  mySerum.width64 = 0;
  mySerum.flags = runtimeFlags;
  g_serumData.nframes = source.frames;
  g_serumData.nocolors = source.colors;
  mySerum.nocolors = g_serumData.nocolors;
  if (g_serumData.nframes == 0 || g_serumData.nocolors == 0 ||
      !ValidateLoadedGeometry(true, "source")) {
    enabled = false;
    return NULL;
  }
  g_serumData.ncompmasks = source.comparisonMasks;
  g_serumData.nsprites = source.sprites;
  g_serumData.nbackgrounds = source.backgrounds;
  g_serumData.is256x64 = source.is256x64 != 0;
  if (source.spritesPerFrame == 0 ||
      source.spritesPerFrame > MAX_SPRITES_PER_FRAME) {
    Log("Invalid number of sprites per frame in the source");
    enabled = false;
    return NULL;
  }
  if (!ValidateNativeGeometry("source")) {
    enabled = false;
    return NULL;
  }
  bool loadExtraDataRequested = false;
  if (!PrepareV2Planes(loadFlags, runtimeFlags, loadExtraDataRequested)) {
    enabled = false;
    return NULL;
  }
  SourceBlockInput input{source};
  ReadV2Blocks(input, SERUM_CROM_FORMAT_VERSION, source.spritesPerFrame,
               21 * sizeof(uint32_t), loadExtraDataRequested);
  if (source.settings && source.settingsSize > 0 &&
      !ApplyCromSettings(std::vector<uint8_t>(
          source.settings, source.settings + source.settingsSize))) {
    Log("Invalid settings in the source");
    enabled = false;
    return NULL;
  }
  return FinishV2Load();
}

SERUM_API Serum_Frame_Struc* Serum_LoadFromSource(
    const Serum_Colorization_Source* source, const char* const csvPath,
    uint8_t flags) {
  SERUM_API_GUARD_START("Serum_LoadFromSource")
  if (!source || !source->fill) {
    Serum_free();
    enabled = false;
    SetLastErrorMessage("Serum_LoadFromSource: no source");
    return NULL;
  }
  return LoadThrough(
      [source](uint8_t loadFlags, uint8_t runtimeFlags) {
        return LoadV2FromSource(*source, loadFlags, runtimeFlags);
      },
      csvPath, flags, "Serum_LoadFromSource");
  SERUM_API_GUARD_END("Serum_LoadFromSource", nullptr)
}

static bool SignConcentrate(const char* const cromcPath,
                            const Serum_Signing_Key& key);

SERUM_API bool Serum_ConcentrateFromSource(
    const Serum_Colorization_Source* source, const char* const cromcPath) {
  return Serum_ConcentrateFromSourceSigned(source, cromcPath, nullptr);
}

SERUM_API bool Serum_ConcentrateFromSourceSigned(
    const Serum_Colorization_Source* source, const char* const cromcPath,
    const Serum_Signing_Key* key) {
  SERUM_API_GUARD_START("Serum_ConcentrateFromSourceSigned")
  if (!source || !source->fill || !cromcPath || cromcPath[0] == '\0') {
    SetLastErrorMessage("Serum_ConcentrateFromSource: no source or path");
    return false;
  }
  // As Serum_Load() does for a raw cROM before it writes the cROMc: both
  // planes, the packing of a machine, the cROMc written right after reading.
  uint8_t runtimeFlags = 0;
  uint8_t loadFlags = runtimeFlags;
  Serum_free();
  BeginColorizationLoad();
  RequestBothPlanesByDefault(false, loadFlags, runtimeFlags);
  loadFlags |= FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES;
  bool saved = false;
  try {
    saved = LoadV2FromSource(*source, loadFlags, runtimeFlags) != NULL &&
            SaveConcentrateTo(cromcPath) &&
            (!key || SignConcentrate(cromcPath, *key));
  } catch (const std::exception& e) {
    SetLastErrorMessage("Serum_ConcentrateFromSource: %s", e.what());
    saved = false;
  }
  Serum_free();
  enabled = false;
  if (!saved && g_lastErrorMessage[0] == '\0') {
    SetLastErrorMessage(
        "Serum_ConcentrateFromSource: the cROMc was not written");
  }
  return saved;
  SERUM_API_GUARD_END("Serum_ConcentrateFromSourceSigned", false)
}

// Start of every load, after Serum_free().
static void BeginColorizationLoad() {
  g_profileDynamicHotPaths = IsEnvFlagEnabled("SERUM_PROFILE_DYNAMIC_HOTPATHS");
  g_profileDynamicHotPathsWindowed =
      IsEnvFlagEnabled("SERUM_PROFILE_DYNAMIC_HOTPATHS_WINDOWED");
  g_profileSparseVectors = IsEnvFlagEnabled("SERUM_PROFILE_SPARSE_VECTORS");
  g_profileRoundTripNs = 0;
  g_profileColorizeFrameV2Ns = 0;
  g_profileColorizeSpriteV2Ns = 0;
  g_profileCheckSpritesV2Ns = 0;
  g_profileColorizeCalls = 0;
  g_profileIdentifyTotalNs = 0;
  g_profileIdentifyNormalNs = 0;
  g_profileIdentifySceneNs = 0;
  g_profileIdentifyCriticalNs = 0;
  g_profileIdentifyNormalCalls = 0;
  g_profileIdentifySceneCalls = 0;
  g_profileIdentifyCriticalCalls = 0;
  g_profilePeakRssBytes = 0;
  g_profileFrameOperationDepth = 0;
  g_profileFrameOperationFinished = false;
  ResetStartupRssProfile();

  mySerum.SerumVersion = g_serumData.SerumVersion = 0;
  mySerum.flags = 0;
  mySerum.frame = NULL;
  mySerum.frame32 = NULL;
  mySerum.frame64 = NULL;
  mySerum.palette = NULL;
  mySerum.rotations = NULL;
  mySerum.rotations32 = NULL;
  mySerum.rotations64 = NULL;
  mySerum.rotationsinframe32 = NULL;
  mySerum.rotationsinframe64 = NULL;
  mySerum.modifiedelements32 = NULL;
  mySerum.modifiedelements64 = NULL;
}

static void RequestBothPlanesByDefault(const bool forceLoadFlags,
                                       uint8_t& loadFlags,
                                       uint8_t& runtimeFlags) {
  // If no specific frame type is requested, activate both
  if (!forceLoadFlags &&
      (loadFlags & (FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES)) == 0) {
    runtimeFlags |= FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES;
    loadFlags |= FLAG_REQUEST_32P_FRAMES | FLAG_REQUEST_64P_FRAMES;
  }
}

// What every successful load does after the colorization data is in place.
static void FinishColorizationLoad(
    const bool loadedFromConcentrate, const bool sceneDataUpdatedFromCsv,
    const std::chrono::steady_clock::time_point loadTotalStart,
    const double csvUpdateMs, const double cromcLoadMs, const double rawLoadMs,
    const double cromcReloadMs) {
  double packingNormalizeMs = 0.0;
  double frameLookupBuildMs = 0.0;
  double frameLookupRestoreMs = 0.0;
  double colorRotationBuildMs = 0.0;
  double spriteSidecarBuildMs = 0.0;
  double criticalLookupInitMs = 0.0;
  const bool rebuildDerivedLookups = !loadedFromConcentrate ||
                                     g_serumData.concentrateFileVersion < 6 ||
                                     sceneDataUpdatedFromCsv;
  if (loadedFromConcentrate && g_serumData.concentrateFileVersion < 6) {
    const auto stageStart = g_profileLoadTimes
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    g_serumData.BuildPackingSidecarsAndNormalize();
    if (g_profileLoadTimes) {
      packingNormalizeMs +=
          DurationMs(stageStart, std::chrono::steady_clock::now());
    }
    NoteStartupRssSample("after-packing-sidecar-normalize");
  }
  if (rebuildDerivedLookups) {
    const auto stageStart = g_profileLoadTimes
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    BuildFrameLookupVectors();
    if (g_profileLoadTimes) {
      frameLookupBuildMs +=
          DurationMs(stageStart, std::chrono::steady_clock::now());
    }
    NoteStartupRssSample("after-frame-lookup-build");
  } else {
    const auto stageStart = g_profileLoadTimes
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    InitFrameLookupRuntimeStateFromStoredData();
    if (g_profileLoadTimes) {
      frameLookupRestoreMs +=
          DurationMs(stageStart, std::chrono::steady_clock::now());
    }
    NoteStartupRssSample("after-frame-lookup-restore");
  }
  if (rebuildDerivedLookups ||
      g_serumData.colorRotationLookupByFrameAndColor.empty()) {
    const auto stageStart = g_profileLoadTimes
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    g_serumData.BuildColorRotationLookup();
    if (g_profileLoadTimes) {
      colorRotationBuildMs +=
          DurationMs(stageStart, std::chrono::steady_clock::now());
    }
    NoteStartupRssSample("after-color-rotation-build");
  }
  if (!g_serumData.HasSpriteRuntimeSidecars() &&
      (!loadedFromConcentrate || g_serumData.concentrateFileVersion < 6)) {
    const auto stageStart = g_profileLoadTimes
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    g_serumData.BuildSpriteRuntimeSidecars();
    if (g_profileLoadTimes) {
      spriteSidecarBuildMs +=
          DurationMs(stageStart, std::chrono::steady_clock::now());
    }
    NoteStartupRssSample("after-sprite-sidecar-build");
  }
  const auto criticalStart = g_profileLoadTimes
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
  InitCriticalTriggerLookupRuntimeState();
  if (g_profileLoadTimes) {
    criticalLookupInitMs +=
        DurationMs(criticalStart, std::chrono::steady_clock::now());
  }
  NoteStartupRssSample("before-runtime");
  LogStartupRssSummary();
  if (g_profileLoadTimes) {
    const double totalMs =
        DurationMs(loadTotalStart, std::chrono::steady_clock::now());
    Log("Perf load total: total=%.3fms cROMcLoad=%.3fms rawLoad=%.3fms "
        "csvUpdate=%.3fms cROMcReload=%.3fms packingNormalize=%.3fms "
        "frameLookupBuild=%.3fms frameLookupRestore=%.3fms "
        "colorRotationBuild=%.3fms spriteSidecarBuild=%.3fms "
        "criticalLookupInit=%.3fms loadedFromConcentrate=%s "
        "concentrateVersion=%u serumVersion=%u",
        totalMs, cromcLoadMs, rawLoadMs, csvUpdateMs, cromcReloadMs,
        packingNormalizeMs, frameLookupBuildMs, frameLookupRestoreMs,
        colorRotationBuildMs, spriteSidecarBuildMs, criticalLookupInitMs,
        loadedFromConcentrate ? "true" : "false",
        g_serumData.concentrateFileVersion, g_serumData.SerumVersion);
  }
  ResetDynamicHotPathProfile();
  // Selects the algorithm only. Do NOT gate this on the extra-plane
  // geometry: the whole-frame upscale path exists precisely when there is
  // no extra plane, and every consult site carries its own geometry guard
  // already.
  runtimeScalingAlgorithm = g_serumData.scalingAlgorithm;
  shadowOffsetModeRuntime = g_serumData.shadowOffsetMode;
  Log("Dynamic shadow offset: %s (%u extra-plane pixel%s)",
      shadowOffsetModeRuntime == SERUM_SHADOW_OFFSET_PROPORTIONAL
          ? "proportional"
          : "native",
      shadowOffsetModeRuntime == SERUM_SHADOW_OFFSET_PROPORTIONAL ? 2u : 1u,
      shadowOffsetModeRuntime == SERUM_SHADOW_OFFSET_PROPORTIONAL ? "s" : "");
}

SERUM_API void Serum_Dispose(void) {
  SERUM_API_GUARD_START("Serum_Dispose")
  Serum_free();
  SERUM_API_GUARD_END_VOID("Serum_Dispose")
}

static void BuildFrameLookupVectors(void) {
  uint32_t numSceneFrames = 0;
  g_serumData.frameIsScene.clear();
  g_serumData.sceneFramesBySignature.clear();
  g_serumData.normalFramesBySignature.clear();
  g_serumData.normalIdentifyBuckets.clear();
  g_serumData.frameToNormalBucket.clear();
  g_serumData.sceneFrameIdByTriplet.clear();

  if (g_serumData.nframes == 0) return;
  g_serumData.frameIsScene.resize(g_serumData.nframes, 0);
  g_serumData.frameToNormalBucket.assign(g_serumData.nframes, 0xffffffffu);
  const uint32_t pixels = NativeFramePixels();

  // The frames of scenes: those the colorization lists, or else those whose
  // originals are scene markers, by signatures in the domain Identify_Frame
  // uses (mask, shape, crc32 over original frame pixels).
  if (g_serumData.SerumVersion == SERUM_V2 && g_serumData.fwidth == 128 &&
      g_serumData.fheight == 32 && g_serumData.sceneGenerator &&
      g_serumData.sceneGenerator->isActive() &&
      g_serumData.sceneFramesFromColorization) {
    // The colorization lists its frames of scenes: no scene marker is
    // generated, and no frame becomes one because its original matches one.
    for (const SerumSceneFrame& sceneFrame : g_serumData.sceneFrames) {
      const uint32_t frameId = sceneFrame.frameId;
      if (frameId >= g_serumData.nframes || g_serumData.frameIsScene[frameId] ||
          g_serumData.IsNoticeFrame(frameId))
        continue;
      g_serumData.frameIsScene[frameId] = 1;
      // The search Serum_RenderScene() falls back to for a step without a
      // frame finds the listed frames only.
      g_serumData
          .sceneFramesBySignature[MakeFrameSignature(
              g_serumData.compmaskID[frameId][0],
              g_serumData.shapecompmode[frameId][0],
              g_serumData.hashcodes[frameId][0])]
          .push_back(frameId);
      g_serumData.sceneFrameIdByTriplet.emplace(
          MakeSceneTripletKey(sceneFrame.sceneId, sceneFrame.group,
                              sceneFrame.frameIndex),
          frameId);
      numSceneFrames++;
    }
    g_serumData.BuildCriticalTriggerLookup();
  } else if (g_serumData.SerumVersion == SERUM_V2 &&
             g_serumData.fwidth == 128 && g_serumData.fheight == 32 &&
             g_serumData.sceneGenerator &&
             g_serumData.sceneGenerator->isActive()) {
    std::unordered_set<uint16_t> uniqueMaskShapeKeys;
    std::vector<std::pair<uint8_t, uint8_t>> uniqueMaskShapes;
    uniqueMaskShapes.reserve(g_serumData.nframes);

    for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
      const uint8_t mask = g_serumData.compmaskID[frameId][0];
      const uint8_t shape = g_serumData.shapecompmode[frameId][0];
      const uint16_t key = (uint16_t(mask) << 8) | shape;
      if (uniqueMaskShapeKeys.insert(key).second) {
        uniqueMaskShapes.emplace_back(mask, shape);
      }
    }

    std::unordered_set<uint64_t> sceneSignatures;
    sceneSignatures.reserve(uniqueMaskShapes.size() * 64);

    // A scene marker is a 128x32 frame, but it is hashed like any ROM frame,
    // over NativeFramePixels(). For an is256x64 project that is 16384 bytes:
    // the marker followed by zeros, which is what the runtime `sceneFrame`
    // buffer holds when a scene is played. Sized and zeroed to match, so the
    // lookup built here agrees with identification there.
    uint8_t generatedSceneFrame[MAX_FRAME_WIDTH * MAX_FRAME_HEIGHT] = {0};
    const auto& scenes = g_serumData.sceneGenerator->getSceneData();
    for (const auto& scene : scenes) {
      // A variant plays its base's frames; it has no markers of its own.
      if (scene.baseSceneId >= 0) continue;
      const int groups = scene.frameGroups > 0 ? scene.frameGroups : 1;
      for (int group = 1; group <= groups; ++group) {
        for (uint16_t frameIndex = 0; frameIndex < scene.frameCount;
             ++frameIndex) {
          if (g_serumData.sceneGenerator->generateFrame(
                  scene.sceneId, frameIndex, generatedSceneFrame, group,
                  true) != 0xffff) {
            continue;
          }
          for (const auto& maskShape : uniqueMaskShapes) {
            uint32_t hash = calc_crc32(generatedSceneFrame, maskShape.first,
                                       pixels, maskShape.second);
            sceneSignatures.insert(
                MakeFrameSignature(maskShape.first, maskShape.second, hash));
          }
        }
      }
    }

    for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
      const uint8_t mask = g_serumData.compmaskID[frameId][0];
      const uint8_t shape = g_serumData.shapecompmode[frameId][0];
      const uint32_t hash = g_serumData.hashcodes[frameId][0];
      if (!g_serumData.IsNoticeFrame(frameId) &&
          sceneSignatures.find(MakeFrameSignature(mask, shape, hash)) !=
              sceneSignatures.end()) {
        g_serumData.frameIsScene[frameId] = 1;
        g_serumData
            .sceneFramesBySignature[MakeFrameSignature(mask, shape, hash)]
            .push_back(frameId);
        numSceneFrames++;
      }
    }

    g_serumData.BuildCriticalTriggerLookup();

    if (g_serumData.concentrateFileVersion >= 6) {
      // Build direct lookup table: (sceneId, group, frameIndex) -> frameId.
      // Keep this as a preprocessing step only; runtime scene rendering can
      // use it to bypass generic scene identification.
      const uint32_t saved_lastfound = lastfound;
      const uint32_t saved_lastfound_scene = lastfound_scene;
      const uint32_t saved_lastframe_full_crc_scene = lastframe_full_crc_scene;
      const bool saved_first_match_scene = first_match_scene;

      first_match_scene = true;
      lastfound_scene = 0;
      lastframe_full_crc_scene = 0;

      for (const auto& scene : scenes) {
        if (scene.baseSceneId >= 0) continue;
        const int groups = scene.frameGroups > 0 ? scene.frameGroups : 1;
        for (int group = 1; group <= groups; ++group) {
          for (uint16_t frameIndex = 0; frameIndex < scene.frameCount;
               ++frameIndex) {
            if (g_serumData.sceneGenerator->generateFrame(
                    scene.sceneId, frameIndex, generatedSceneFrame, group,
                    true) != 0xffff) {
              continue;
            }
            const uint32_t identified =
                Identify_Frame(generatedSceneFrame, true);
            if (identified == IDENTIFY_NO_FRAME) {
              continue;
            }
            const uint32_t frameId = (identified == IDENTIFY_SAME_FRAME)
                                         ? lastfound_scene
                                         : identified;
            if (frameId >= g_serumData.nframes) {
              continue;
            }
            g_serumData.sceneFrameIdByTriplet[MakeSceneTripletKey(
                scene.sceneId, static_cast<uint8_t>(group), frameIndex)] =
                frameId;
          }
        }
      }

      lastfound = saved_lastfound;
      lastfound_scene = saved_lastfound_scene;
      lastframe_full_crc_scene = saved_lastframe_full_crc_scene;
      first_match_scene = saved_first_match_scene;
    }
  }

  for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
    // The notice frame is shown by libserum itself, never identified.
    if (g_serumData.frameIsScene[frameId] != 0 ||
        g_serumData.IsNoticeFrame(frameId)) {
      continue;
    }
    const uint8_t mask = g_serumData.compmaskID[frameId][0];
    const uint8_t shape = g_serumData.shapecompmode[frameId][0];
    const uint32_t hash = g_serumData.hashcodes[frameId][0];
    uint32_t bucketIndex = 0xffffffffu;
    for (uint32_t i = 0; i < g_serumData.normalIdentifyBuckets.size(); ++i) {
      const auto& bucket = g_serumData.normalIdentifyBuckets[i];
      if (bucket.mask == mask && bucket.shape == shape) {
        bucketIndex = i;
        break;
      }
    }
    if (bucketIndex == 0xffffffffu) {
      bucketIndex =
          static_cast<uint32_t>(g_serumData.normalIdentifyBuckets.size());
      g_serumData.normalIdentifyBuckets.push_back({mask, shape, 0});
    }
    g_serumData.frameToNormalBucket[frameId] = bucketIndex;
    g_serumData.normalFramesBySignature[MakeFrameSignature(mask, shape, hash)]
        .push_back(frameId);
  }

  Log("Loaded %d frames and %d rotation scene frames",
      g_serumData.nframes - numSceneFrames, numSceneFrames);

  lastfound_scene = 0;
  for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
    if (g_serumData.frameIsScene[frameId]) {
      lastfound_scene = frameId;
      break;
    }
  }

  lastfound_normal = 0;
  for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
    if (!g_serumData.frameIsScene[frameId] &&
        !g_serumData.IsNoticeFrame(frameId)) {
      lastfound_normal = frameId;
      break;
    }
  }
}

static uint64_t MakeFrameSignature(uint8_t mask, uint8_t shape, uint32_t hash) {
  return (uint64_t(mask) << 40) | (uint64_t(shape) << 32) | hash;
}

static uint64_t MakeSceneTripletKey(uint16_t sceneId, uint8_t group,
                                    uint16_t frameIndex) {
  return (uint64_t(sceneId) << 24) | (uint64_t(group) << 16) |
         uint64_t(frameIndex);
}

static void InitFrameLookupRuntimeStateFromStoredData(void) {
  if (g_serumData.frameIsScene.size() != g_serumData.nframes) {
    BuildFrameLookupVectors();
    return;
  }

  uint32_t numSceneFrames = 0;
  for (uint8_t isScene : g_serumData.frameIsScene) {
    if (isScene) numSceneFrames++;
  }
  Log("Loaded %d frames and %d rotation scene frames",
      g_serumData.nframes - numSceneFrames, numSceneFrames);

  lastfound_scene = 0;
  for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
    if (g_serumData.frameIsScene[frameId]) {
      lastfound_scene = frameId;
      break;
    }
  }

  lastfound_normal = 0;
  for (uint32_t frameId = 0; frameId < g_serumData.nframes; ++frameId) {
    if (!g_serumData.frameIsScene[frameId] &&
        !g_serumData.IsNoticeFrame(frameId)) {
      lastfound_normal = frameId;
      break;
    }
  }
}

uint32_t Identify_Frame(uint8_t* frame, bool sceneFrameRequested) {
  const auto profileStart = g_profileDynamicHotPaths
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
  auto finishProfile = [&](uint32_t result) -> uint32_t {
    if (g_profileDynamicHotPaths) {
      const uint64_t elapsedNs =
          (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - profileStart)
              .count();
      g_profileIdentifyTotalNs += elapsedNs;
      if (sceneFrameRequested) {
        g_profileIdentifySceneNs += elapsedNs;
        ++g_profileIdentifySceneCalls;
      } else {
        g_profileIdentifyNormalNs += elapsedNs;
        ++g_profileIdentifyNormalCalls;
      }
    }
    return result;
  };
  if (!cromloaded) return finishProfile(IDENTIFY_NO_FRAME);
  DebugLogFrameMetadataIfRequested(g_debugTargetFrameId);
  uint32_t tj = sceneFrameRequested
                    ? lastfound_scene
                    : lastfound_normal;  // stream-local search start
  const uint32_t pixels = NativeFramePixels();
  const uint32_t inputCrc =
      DebugInputCrcWanted() ? crc32_fast(frame, pixels) : 0;
  uint32_t& lastfound_stream =
      sceneFrameRequested ? lastfound_scene : lastfound_normal;
  bool& first_match =
      sceneFrameRequested ? first_match_scene : first_match_normal;
  uint32_t& lastframe_full_crc = sceneFrameRequested
                                     ? lastframe_full_crc_scene
                                     : lastframe_full_crc_normal;
  if (!sceneFrameRequested) {
    const uint32_t bucketCount =
        static_cast<uint32_t>(g_serumData.normalIdentifyBuckets.size());
    if (bucketCount == 0 ||
        g_serumData.frameToNormalBucket.size() != g_serumData.nframes) {
      if (DebugIdentifyVerboseEnabled() &&
          DebugTraceMatchesInputCrc(inputCrc)) {
        Log("Serum debug identify miss: inputCrc=%u sceneRequested=false",
            inputCrc);
      }
      return finishProfile(IDENTIFY_NO_FRAME);
    }
    std::vector<uint8_t> bucketVisited(bucketCount, 0);
    do {
      if (g_serumData.frameIsScene[tj] != 0) {
        if (++tj >= g_serumData.nframes) tj = 0;
        continue;
      }

      const uint32_t bucketIndex = g_serumData.frameToNormalBucket[tj];
      if (bucketIndex >= bucketCount || bucketVisited[bucketIndex]) {
        if (++tj >= g_serumData.nframes) tj = 0;
        continue;
      }
      bucketVisited[bucketIndex] = 1;

      const auto& bucket = g_serumData.normalIdentifyBuckets[bucketIndex];
      const uint8_t mask = bucket.mask;
      const uint8_t Shape = bucket.shape;

      const uint32_t Hashc = calc_crc32(frame, mask, pixels, Shape);
      if (DebugIdentifyVerboseEnabled() && DebugTraceMatches(inputCrc, tj)) {
        Log("Serum debug identify seed: inputCrc=%u startFrame=%u "
            "sceneRequested=false mask=%u shape=%u hash=%u",
            inputCrc, tj, mask, Shape, Hashc);
      }

      auto normalSigIt = g_serumData.normalFramesBySignature.find(
          MakeFrameSignature(mask, Shape, Hashc));
      if (normalSigIt != g_serumData.normalFramesBySignature.end() &&
          !normalSigIt->second.empty()) {
        const uint32_t candidateFrameId =
            SelectFrameIdInWrapOrder(normalSigIt->second, tj);
        const uint32_t resolved = ResolveIdentifiedFrameMatch(
            frame, inputCrc, candidateFrameId, mask, first_match,
            lastfound_stream, lastframe_full_crc);
        if (resolved != IDENTIFY_NO_FRAME) {
          return finishProfile(resolved);
        }
      }

      if (++tj >= g_serumData.nframes) tj = 0;
    } while (tj != lastfound_stream);

    if (DebugIdentifyVerboseEnabled() && DebugTraceMatchesInputCrc(inputCrc)) {
      Log("Serum debug identify miss: inputCrc=%u sceneRequested=false",
          inputCrc);
    }
    return finishProfile(IDENTIFY_NO_FRAME);
  }

  memset(framechecked, false, g_serumData.nframes);
  // Every frame with the same mask and shape mode gives the same hash, and the
  // first hash found among the scene signatures ends the search. So a pair
  // that found nothing is not hashed again.
  std::bitset<65536> maskShapeChecked;
  do {
    if (g_serumData.frameIsScene[tj] != (sceneFrameRequested ? 1 : 0)) {
      if (++tj >= g_serumData.nframes) tj = 0;
      continue;
    }
    if (!framechecked[tj]) {
      // calculate the hashcode for the generated frame with the mask and
      // shapemode of the current crom frame
      uint8_t mask = g_serumData.compmaskID[tj][0];
      uint8_t Shape = g_serumData.shapecompmode[tj][0];
      const uint16_t maskShape = (uint16_t(mask) << 8) | Shape;
      if (maskShapeChecked.test(maskShape)) {
        framechecked[tj] = true;
        if (++tj >= g_serumData.nframes) tj = 0;
        continue;
      }
      maskShapeChecked.set(maskShape);
      uint32_t Hashc = calc_crc32(frame, mask, pixels, Shape);
      if (DebugIdentifyVerboseEnabled() && DebugTraceMatches(inputCrc, tj)) {
        Log("Serum debug identify seed: inputCrc=%u startFrame=%u "
            "sceneRequested=%s mask=%u shape=%u hash=%u",
            inputCrc, tj, sceneFrameRequested ? "true" : "false", mask, Shape,
            Hashc);
      }
      if (sceneFrameRequested) {
        auto sigIt = g_serumData.sceneFramesBySignature.find(
            MakeFrameSignature(mask, Shape, Hashc));
        if (sigIt == g_serumData.sceneFramesBySignature.end()) {
          framechecked[tj] = true;
          if (++tj >= g_serumData.nframes) tj = 0;
          continue;
        }
        for (uint32_t ti : sigIt->second) {
          if (DebugIdentifyVerboseEnabled() &&
              DebugTraceMatches(inputCrc, ti)) {
            Log("Serum debug identify scene candidate: inputCrc=%u "
                "frameId=%u "
                "mask=%u shape=%u hash=%u storedHash=%u lastfound=%u",
                inputCrc, ti, mask, Shape, Hashc, g_serumData.hashcodes[ti][0],
                lastfound_stream);
          }
          if (first_match || ti != lastfound_stream || mask < 255) {
            if (DebugIdentifyVerboseEnabled() &&
                DebugTraceMatches(inputCrc, ti)) {
              Log("Serum debug identify decision: inputCrc=%u frameId=%u "
                  "reason=%s firstMatch=%s lastfoundStream=%u mask=%u "
                  "fullCrcBefore=%u",
                  inputCrc, ti,
                  first_match ? "first-match"
                              : (ti != lastfound_stream ? "new-frame-id"
                                                        : "mask-lt-255"),
                  first_match ? "true" : "false", lastfound_stream, mask,
                  lastframe_full_crc);
            }
            lastfound_stream = ti;
            lastfound = ti;
            lastframe_full_crc = crc32_fast(frame, pixels);
            first_match = false;
            return finishProfile(ti);
          }

          uint32_t full_crc = crc32_fast(frame, pixels);
          if (full_crc != lastframe_full_crc) {
            if (DebugIdentifyVerboseEnabled() &&
                DebugTraceMatches(inputCrc, ti)) {
              Log("Serum debug identify decision: inputCrc=%u frameId=%u "
                  "reason=full-crc-diff firstMatch=%s lastfoundStream=%u "
                  "mask=%u fullCrcBefore=%u fullCrcNow=%u",
                  inputCrc, ti, first_match ? "true" : "false",
                  lastfound_stream, mask, lastframe_full_crc, full_crc);
            }
            lastframe_full_crc = full_crc;
            lastfound = ti;
            return finishProfile(ti);
          }
          if (DebugIdentifyVerboseEnabled() &&
              DebugTraceMatches(inputCrc, ti)) {
            Log("Serum debug identify decision: inputCrc=%u frameId=%u "
                "reason=same-frame firstMatch=%s lastfoundStream=%u mask=%u "
                "fullCrc=%u",
                inputCrc, ti, first_match ? "true" : "false", lastfound_stream,
                mask, full_crc);
          }
          lastfound = ti;
          return finishProfile(IDENTIFY_SAME_FRAME);
        }
        framechecked[tj] = true;
        if (++tj >= g_serumData.nframes) tj = 0;
        continue;
      }
      framechecked[tj] = true;
    }
    if (++tj >= g_serumData.nframes) tj = 0;
  } while (tj != lastfound_stream);

  if (DebugIdentifyVerboseEnabled() && DebugTraceMatchesInputCrc(inputCrc)) {
    Log("Serum debug identify miss: inputCrc=%u sceneRequested=%s", inputCrc,
        sceneFrameRequested ? "true" : "false");
  }
  return finishProfile(IDENTIFY_NO_FRAME);  // we found no corresponding frame
}

static uint32_t BuildRuntimeFeatureFlags(uint32_t frameId) {
  uint32_t featureFlags = 0;

  if (frameId == IDENTIFY_NO_FRAME) {
    return featureFlags;
  }

  if (frameId == 0xfffffffd) {
    return SERUM_RUNTIME_FEATURE_MONOCHROME_FALLBACK;
  }

  if (frameId >= g_serumData.nframes) {
    return featureFlags;
  }

  featureFlags |= SERUM_RUNTIME_FEATURE_MATCHED;

  if (g_serumData.backgroundIDs[frameId][0] < g_serumData.nbackgrounds) {
    featureFlags |= SERUM_RUNTIME_FEATURE_BACKGROUND;
  }

  if (frameId < g_serumData.frameHasDynamic.size() &&
      g_serumData.frameHasDynamic[frameId] > 0) {
    featureFlags |= SERUM_RUNTIME_FEATURE_DYNAMIC;
  }

  if (frameId < g_serumData.frameHasDynamicExtra.size() &&
      g_serumData.frameHasDynamicExtra[frameId] > 0) {
    featureFlags |= SERUM_RUNTIME_FEATURE_DYNAMIC_EXTRA;
  }

  const uint32_t spriteSlots = g_serumData.SpritesPerFrame();
  const uint16_t* frameSprites = g_serumData.framesprites[frameId];
  for (uint32_t spriteIndex = 0; spriteIndex < spriteSlots; ++spriteIndex) {
    if (frameSprites[spriteIndex] != SERUM_NO_SPRITE) {
      featureFlags |= SERUM_RUNTIME_FEATURE_SPRITES;
      break;
    }
  }

  if (frameId < g_serumData.frameHasShapeSprite.size() &&
      g_serumData.frameHasShapeSprite[frameId] > 0) {
    featureFlags |= SERUM_RUNTIME_FEATURE_SHAPE_SPRITES;
  }

  const uint16_t* rotations = g_serumData.colorrotations_v2[frameId];
  for (uint8_t rotationIndex = 0; rotationIndex < MAX_COLOR_ROTATION_V2;
       ++rotationIndex) {
    if (rotations[rotationIndex * MAX_LENGTH_COLOR_ROTATION] > 0) {
      featureFlags |= SERUM_RUNTIME_FEATURE_COLOR_ROTATION;
      break;
    }
  }

  if (frameId < g_serumData.frameIsScene.size() &&
      g_serumData.frameIsScene[frameId] > 0) {
    featureFlags |= SERUM_RUNTIME_FEATURE_SCENE;
  }

  if (g_serumData.triggerIDs[frameId][0] < 0xffffffff ||
      (g_serumData.SerumVersion == SERUM_V2 &&
       (g_serumData.pupTriggerIDs[frameId][0] < 0xffffffff ||
        g_serumData.monochromeTriggerIDs[frameId][0] < 0xffffffff))) {
    featureFlags |= SERUM_RUNTIME_FEATURE_TRIGGER;
  }

  return featureFlags;
}

void GetSpriteSize(uint16_t nospr, int* pswid, int* pshei,
                   const uint8_t* spriteData, int sswid, int sshei,
                   const uint8_t* spriteOpaque) {
  *pswid = *pshei = 0;
  if (nospr >= g_serumData.nsprites) return;
  if (!spriteData) return;
  for (int tj = 0; tj < sshei; tj++) {
    for (int ti = 0; ti < sswid; ti++) {
      if (spriteOpaque[tj * sswid + ti] > 0) {
        if (tj > *pshei) *pshei = tj;
        if (ti > *pswid) *pswid = ti;
      }
    }
  }
  (*pshei)++;
  (*pswid)++;
}

// poffx and poffy, when given, take the offset each sprite was moved by from
// where it was found (SerumSpriteOffset): Colorize_Spritev2() reads the ROM
// shades of its dynamic pixels there.
bool Check_Spritesv2(uint8_t* recframe, uint32_t quelleframe,
                     uint16_t* pquelsprites, uint8_t* nspr, uint16_t* pfrx,
                     uint16_t* pfry, uint16_t* pspx, uint16_t* pspy,
                     uint16_t* pwid, uint16_t* phei, int16_t* poffx = nullptr,
                     int16_t* poffy = nullptr) {
  *nspr = 0;
  // Sprites are matched against the ROM frame as it arrives, at its own
  // resolution, never against a scaled version of it: the bounding boxes, the
  // detection areas and the positions reported are ROM-frame coordinates. For
  // an is256x64 project that frame is 256x64, not the 128x32 original plane.
  const uint32_t nativeWidth = NativeFrameWidth();
  const uint32_t nativeHeight = NativeFrameHeight();
  if (nativeWidth < 4 || quelleframe >= g_serumData.nframes) {
    return false;
  }

  serum_accel::BeginSpriteDetection();

  const uint16_t* frameSpriteBoundingBoxes =
      g_serumData.framespriteBB[quelleframe];
  uint32_t candidateStart = 0;
  uint32_t candidateEnd = 0;
  const bool hasCandidateSidecars =
      g_serumData.spriteCandidateOffsets.size() ==
          static_cast<size_t>(g_serumData.nframes) + 1 &&
      g_serumData.spriteCandidateIds.size() ==
          g_serumData.spriteCandidateSlots.size();
  if (hasCandidateSidecars) {
    candidateStart = g_serumData.spriteCandidateOffsets[quelleframe];
    candidateEnd = g_serumData.spriteCandidateOffsets[quelleframe + 1];
    if (candidateEnd > g_serumData.spriteCandidateIds.size()) {
      candidateEnd =
          static_cast<uint32_t>(g_serumData.spriteCandidateIds.size());
    }
  }

  bool hasShapeFrameBuffer = false;
  const bool frameHasShapeCandidates =
      hasCandidateSidecars &&
      quelleframe < g_serumData.frameHasShapeSprite.size() &&
      g_serumData.frameHasShapeSprite[quelleframe] > 0;
  const uint32_t candidateCount = hasCandidateSidecars
                                      ? (candidateEnd - candidateStart)
                                      : g_serumData.SpritesPerFrame();
  DebugLogSpriteCheckStart(quelleframe, candidateCount, hasCandidateSidecars,
                           frameHasShapeCandidates);
  for (uint32_t candidateIndex = 0; candidateIndex < candidateCount;
       ++candidateIndex) {
    uint16_t qspr = SERUM_NO_SPRITE;
    uint8_t spriteSlot = 0;
    if (hasCandidateSidecars) {
      qspr = g_serumData.spriteCandidateIds[candidateStart + candidateIndex];
      spriteSlot =
          g_serumData.spriteCandidateSlots[candidateStart + candidateIndex];
    } else {
      qspr = g_serumData.framesprites[quelleframe][candidateIndex];
      if (qspr == SERUM_NO_SPRITE) {
        break;
      }
      spriteSlot = static_cast<uint8_t>(candidateIndex);
    }
    if (qspr >= g_serumData.nsprites ||
        spriteSlot >= g_serumData.SpritesPerFrame()) {
      continue;
    }

    if (!g_serumData.spriteoriginal.hasData(qspr) ||
        !g_serumData.spriteoriginal_opaque.hasData(qspr)) {
      continue;
    }
    serum_accel::BeginSpriteCandidate(g_serumData, qspr);
    uint8_t* Frame = recframe;
    const bool isshapecheck = qspr < g_serumData.spriteUsesShape.size()
                                  ? (g_serumData.spriteUsesShape[qspr] > 0)
                                  : (g_serumData.sprshapemode[qspr][0] > 0);
    if (isshapecheck && frameHasShapeCandidates) {
      if (!hasShapeFrameBuffer) {
        for (int i = 0; i < nativeWidth * nativeHeight; i++) {
          frameshape[i] = (Frame[i] > 0) ? 1 : 0;
        }
        hasShapeFrameBuffer = true;
      }
      Frame = frameshape;
    }
    // A shape-mode sprite is matched against the lit/unlit copy of the frame,
    // which is only made when the frame's candidate list announced such a
    // sprite. Without the announcement the sprite is never found.
    const bool hasFrameToSearch = !isshapecheck || hasShapeFrameBuffer;

    const int spw = (qspr < g_serumData.spriteWidth.size())
                        ? g_serumData.spriteWidth[qspr]
                        : MAX_SPRITE_WIDTH;
    const int sph = (qspr < g_serumData.spriteHeight.size())
                        ? g_serumData.spriteHeight[qspr]
                        : MAX_SPRITE_HEIGHT;

    const SerumSpriteOffset* slotOffset =
        g_serumData.SpriteOffset(quelleframe, spriteSlot);
    short minxBB = (short)(frameSpriteBoundingBoxes[spriteSlot * 4]);
    short minyBB = (short)(frameSpriteBoundingBoxes[spriteSlot * 4 + 1]);
    short maxxBB = (short)(frameSpriteBoundingBoxes[spriteSlot * 4 + 2]);
    short maxyBB = (short)(frameSpriteBoundingBoxes[spriteSlot * 4 + 3]);
    if (minxBB > maxxBB || minyBB > maxyBB || maxxBB - minxBB < 3) {
      continue;
    }

    const uint32_t detectStart = qspr < g_serumData.spriteDetectOffsets.size()
                                     ? g_serumData.spriteDetectOffsets[qspr]
                                     : 0;
    const uint32_t detectEnd =
        (qspr + 1) < g_serumData.spriteDetectOffsets.size()
            ? g_serumData.spriteDetectOffsets[qspr + 1]
            : detectStart;
    DebugLogSpriteCandidate(quelleframe, qspr, spriteSlot, isshapecheck,
                            detectEnd - detectStart, minxBB, minyBB, maxxBB,
                            maxyBB, spw, sph);
    if (!hasFrameToSearch) {
      continue;
    }
    for (uint32_t tm = detectStart; tm < detectEnd; tm++) {
      const auto& detMeta = g_serumData.spriteDetectMeta[tm];
      // The detection word was found at (tx, ty): is the sprite there? Returns
      // true once the frame's sprite list is full.
      auto checkAt = [&](short tx, short ty) -> bool {
        const uint16_t sddp = detMeta.detectionWordPos;
        short frax = (short)tx;  // position in the frame of the detection dword
        short fray = (short)ty;
        short sprx =
            (short)(sddp % MAX_SPRITE_WIDTH);  // position in the sprite
                                               // of the detection dword
        short spry = (short)(sddp / MAX_SPRITE_WIDTH);
        // details of the det area:
        const short detx = static_cast<short>(detMeta.detectX);
        const short dety = static_cast<short>(detMeta.detectY);
        const short detw = static_cast<short>(detMeta.detectWidth);
        const short deth = static_cast<short>(detMeta.detectHeight);
        // if the detection area starts before the frame (left or top),
        // continue:
        if ((frax - minxBB < sprx - detx) || (fray - minyBB < spry - dety)) {
          DebugLogSpriteRejected(quelleframe, qspr, spriteSlot, "bbox-start",
                                 tm - detectStart, frax, fray, 0, 0,
                                 static_cast<uint32_t>(frax - minxBB),
                                 static_cast<uint32_t>(sprx - detx),
                                 static_cast<uint32_t>(fray - minyBB),
                                 static_cast<uint32_t>(spry - dety));
          return false;
        }
        // position of the detection area in the frame
        int offsx = frax - sprx + detx;
        int offsy = fray - spry + dety;
        // if the detection area extends beyond the bounding box (right or
        // bottom), continue:
        if ((offsx + detw > (int)maxxBB + 1) ||
            (offsy + deth > (int)maxyBB + 1)) {
          DebugLogSpriteRejected(
              quelleframe, qspr, spriteSlot, "bbox-end", tm - detectStart, frax,
              fray, static_cast<short>(offsx), static_cast<short>(offsy),
              static_cast<uint32_t>(offsx + detw),
              static_cast<uint32_t>((int)maxxBB + 1),
              static_cast<uint32_t>(offsy + deth),
              static_cast<uint32_t>((int)maxyBB + 1));
          return false;
        }
        DebugLogSpriteDetectionWord(quelleframe, qspr, tm - detectStart,
                                    detMeta.detectionWord, frax, fray,
                                    static_cast<short>(offsx),
                                    static_cast<short>(offsy), detw, deth);
        // we can now check if the full detection area is around the found
        // detection dword
        serum_accel::SpriteAreaMismatch mismatch;
        const bool notthere = !serum_accel::SpriteAreaMatches(
            g_serumData, tm, qspr, isshapecheck, Frame, nativeWidth, offsx,
            offsy, &mismatch);
        if (notthere) {
          DebugLogSpriteRejected(
              quelleframe, qspr, spriteSlot, mismatch.reason, tm - detectStart,
              frax, fray, static_cast<short>(offsx), static_cast<short>(offsy),
              mismatch.a, mismatch.b, mismatch.c, mismatch.d);
        }
        if (!notthere) {
          pquelsprites[*nspr] = qspr;
          if (frax - minxBB < sprx) {
            pspx[*nspr] =
                (uint16_t)(sprx -
                           (frax - minxBB));  // display sprite from point
            pfrx[*nspr] = (uint16_t)minxBB;
            pwid[*nspr] = std::min((uint16_t)(spw - pspx[*nspr]),
                                   (uint16_t)(maxxBB - minxBB + 1));
          } else {
            pspx[*nspr] = 0;
            pfrx[*nspr] = (uint16_t)(frax - sprx);
            pwid[*nspr] =
                std::min((uint16_t)(maxxBB - pfrx[*nspr] + 1), (uint16_t)spw);
          }
          if (fray - minyBB < spry) {
            pspy[*nspr] = (uint16_t)(spry - (fray - minyBB));
            pfry[*nspr] = (uint16_t)minyBB;
            phei[*nspr] = std::min((uint16_t)(sph - pspy[*nspr]),
                                   (uint16_t)(maxyBB - minyBB + 1));
          } else {
            pspy[*nspr] = 0;
            pfry[*nspr] = (uint16_t)(fray - spry);
            phei[*nspr] =
                std::min((uint16_t)(maxyBB - pfry[*nspr] + 1), (uint16_t)sph);
          }
          // An offset moves the sprite, cut to its bounding box, by that
          // much: drawn in the bounding box moved alike, as far as that lies
          // in the frame.
          if (slotOffset) {
            int x = pfrx[*nspr] + slotOffset->x;
            int y = pfry[*nspr] + slotOffset->y;
            int sx = pspx[*nspr], sy = pspy[*nspr];
            int w = pwid[*nspr], h = phei[*nspr];
            if (x < 0) {
              sx -= x;
              w += x;
              x = 0;
            }
            if (y < 0) {
              sy -= y;
              h += y;
              y = 0;
            }
            w = std::min(w, (int)nativeWidth - x);
            h = std::min(h, (int)nativeHeight - y);
            if (w <= 0 || h <= 0) {
              DebugLogSpriteRejected(quelleframe, qspr, spriteSlot,
                                     "offset-outside-frame", tm - detectStart,
                                     frax, fray, 0, 0, 0, 0, 0, 0);
              return false;
            }
            pfrx[*nspr] = (uint16_t)x;
            pfry[*nspr] = (uint16_t)y;
            pspx[*nspr] = (uint16_t)sx;
            pspy[*nspr] = (uint16_t)sy;
            pwid[*nspr] = (uint16_t)w;
            phei[*nspr] = (uint16_t)h;
          }
          if (poffx) poffx[*nspr] = slotOffset ? slotOffset->x : 0;
          if (poffy) poffy[*nspr] = slotOffset ? slotOffset->y : 0;
          // we check the identical sprites as there may be duplicate due
          // to the multi detection zones
          bool identicalfound = false;
          for (uint8_t tk = 0; tk < *nspr; tk++) {
            if ((pquelsprites[*nspr] == pquelsprites[tk]) &&
                (pfrx[*nspr] == pfrx[tk]) && (pfry[*nspr] == pfry[tk]) &&
                (pwid[*nspr] == pwid[tk]) && (phei[*nspr] == phei[tk]))
              identicalfound = true;
          }
          DebugLogSpriteAccepted(quelleframe, qspr, spriteSlot, pfrx[*nspr],
                                 pfry[*nspr], pspx[*nspr], pspy[*nspr],
                                 pwid[*nspr], phei[*nspr], identicalfound);
          if (identicalfound) {
            DebugLogSpriteRejected(quelleframe, qspr, spriteSlot, "duplicate",
                                   tm - detectStart, frax, fray, pfrx[*nspr],
                                   pfry[*nspr], pspx[*nspr], pspy[*nspr],
                                   pwid[*nspr], phei[*nspr]);
          }
          if (!identicalfound) {
            (*nspr)++;
            if (*nspr == MAX_SPRITES_PER_FRAME) return true;
          }
        }
        return false;
      };

      // Every place the word occurs inside the bounding box, in the order a
      // row-by-row scan of the box reaches them -- the order sprites are
      // reported and drawn in.
      serum_accel::SpriteWordSearch search;
      search.frame = Frame;
      search.width = nativeWidth;
      search.height = nativeHeight;
      search.word = detMeta.detectionWord;
      search.minX = minxBB;
      search.minY = minyBB;
      search.maxX = maxxBB;
      search.maxY = maxyBB;
      const auto visit = [](void* context, short tx, short ty) -> bool {
        return (*static_cast<decltype(checkAt)*>(context))(tx, ty);
      };
      if (serum_accel::FindSpriteWord(search, visit, &checkAt)) return true;
    }
  }
  DebugLogSpriteCheckResult(quelleframe, *nspr);
  if (*nspr > 0) return true;
  return false;
}

bool CheckExtraFrameAvailable(uint32_t frID) {
  // Check if there is an extra frame for this frame
  // (and if all the sprites and background involved are available)
  if (g_serumData.isextraframe[frID][0] == 0) return false;
  if (g_serumData.backgroundIDs[frID][0] < 0xffff &&
      g_serumData.isextrabackground[g_serumData.backgroundIDs[frID][0]][0] == 0)
    return false;
  const uint32_t slots = g_serumData.SpritesPerFrame();
  for (uint32_t ti = 0; ti < slots; ti++) {
    const uint16_t spriteId = g_serumData.framesprites[frID][ti];
    if (spriteId != SERUM_NO_SPRITE && spriteId < g_serumData.nsprites &&
        g_serumData.isextrasprite[spriteId][0] == 0)
      return false;
  }
  return true;
}

bool ColorInRotation(uint32_t IDfound, uint16_t col, uint16_t* norot,
                     uint16_t* posinrot, bool isextra) {
  // Fast path: precomputed O(1) lookup built at load time.
  if (g_serumData.TryGetColorRotation(IDfound, col, isextra, *norot,
                                      *posinrot)) {
    return true;
  }
  // Both halves, not just the slot. The composite copies the offset through
  // unconditionally, so leaving it behind reads uninitialised memory -- which
  // made the plane differ between two runs of the same build over the same
  // frames. Nothing acts on the value while the slot says 0xffff, but it must
  // still be a value.
  *norot = 0xffff;
  *posinrot = 0xffff;
  return false;
}

// ColorInRotation() for a pixel of a plane; `planeRotates` is what
// serum_accel::PlaneMayRotate() returned for that plane.
static inline bool ColorInRotationOnPlane(bool planeRotates, uint32_t IDfound,
                                          uint16_t col, uint16_t* norot,
                                          uint16_t* posinrot, bool isextra) {
  if (!planeRotates) {
    *norot = 0xffff;
    *posinrot = 0xffff;
    return false;
  }
  return ColorInRotation(IDfound, col, norot, posinrot, isextra);
}

// defer: record the shadow instead of painting it, leaving the pixel to be
// rendered as background so the upscale reads a shadow-free picture. See
// sdShadowColour. isdynapix is left alone in that case -- the pixel is not
// dynamic content yet, and marking it would stop the static pass filling in
// what the shadow sits on.
//
// prot: the per-pixel rotation entries of the plane pfr is. A shadow painted
// here is a flat colour and takes no part in a rotation, so its entry is set
// to 0xffff with it. The pixel loop does not do that: it skips a pixel a
// shadow has claimed, so the entry kept what an earlier frame had put there,
// or what the allocation held on the first frame, and Serum_Rotate() then
// animated the shadow. A shadow painted over a pixel the loop had already
// rendered kept that pixel's entry the same way.
void CheckDynaShadow(uint16_t* pfr, uint16_t* prot,
                     const uint8_t* shadowDirByLayer,
                     const uint16_t* shadowColorByLayer, uint8_t dynacouche,
                     uint8_t* isdynapix, uint16_t fx, uint16_t fy, uint32_t fw,
                     uint32_t fh, bool defer = false) {
  const uint8_t dsdir = shadowDirByLayer ? shadowDirByLayer[dynacouche] : 0;
  const uint16_t tcol = shadowColorByLayer ? shadowColorByLayer[dynacouche] : 0;
  if (dsdir == 0) return;

  static const int8_t kNeighborDx[8] = {-1, 0, 1, 1, 1, 0, -1, -1};
  static const int8_t kNeighborDy[8] = {-1, -1, -1, 0, 1, 1, 1, 0};
  for (uint8_t bit = 0; bit < 8; ++bit) {
    if ((dsdir & (1u << bit)) == 0) continue;
    const int32_t nx = (int32_t)fx + kNeighborDx[bit];
    const int32_t ny = (int32_t)fy + kNeighborDy[bit];
    if (nx < 0 || ny < 0 || nx >= (int32_t)fw || ny >= (int32_t)fh) continue;
    const uint32_t neighborIndex = (uint32_t)ny * fw + (uint32_t)nx;
    if (isdynapix[neighborIndex] != 0) continue;
    if (defer) {
      // First shadow wins, exactly as painting in place did -- the claim is
      // what isdynapix stood for here.
      if (sdShadowClaim[neighborIndex]) continue;
      sdShadowClaim[neighborIndex] = 1;
      sdShadowColour[neighborIndex] = tcol;
      sdShadowClaimAny = true;
      continue;
    }
    isdynapix[neighborIndex] = 1;
    pfr[neighborIndex] = tcol;
    if (prot) {
      prot[neighborIndex * 2] = 0xffff;
      prot[neighborIndex * 2 + 1] = 0xffff;
    }
  }
}

void Colorize_Framev2(uint8_t* frame, uint32_t IDfound,
                      bool applySceneBackground = false,
                      bool blackOutStaticContent = false,
                      bool replaceDynamicBlackContent = false,
                      bool suppressFrameBackgroundImage = false) {
  uint16_t tj, ti;
  // Generate the colorized version of a frame once identified in the crom
  // frames
  // Layer mode: 32p content with a 64p output request. The frame is rendered
  // once at SD as a "scaled layer" and composited over natively rendered HD
  // statics. Outside layer mode -- notably 64p-native content, where the
  // extra plane is a downscale rather than an upscale -- the historical
  // all-or-nothing path is kept unchanged.
  const bool layerMode = upscaleExtraFromOriginal;
  // See ColorInRotationOnPlane().
  const bool originalPlaneRotates =
      serum_accel::PlaneMayRotate(g_serumData, IDfound, false);
  const bool extraPlaneRotates =
      serum_accel::PlaneMayRotate(g_serumData, IDfound, true);
  // Record dynamic shadows rather than painting them; see sdShadowColour.
  const bool deferSdShadows = layerMode && sdShadowClaim && sdShadowColour;
  // In layer mode the HD gate no longer requires every referenced sprite to
  // have an HD version: sprites are their own layer now.
  const bool isextra = layerMode ? HasHdStaticContent(IDfound)
                                 : CheckExtraFrameAvailable(IDfound);
  // Dynamic sets that colour only the original plane (SerumOriginalOnlySets).
  // Their zones stay out of the scaled layer, so the frame's own extra plane
  // shows there; without extra content of its own the layer is the whole
  // picture and they are scaled like every other set.
  const uint32_t originalOnlySets =
      (layerMode && isextra) ? g_serumData.OriginalOnlySets(IDfound) : 0;
  const auto inScaledLayer = [originalOnlySets](uint8_t set) {
    return set >= 32 || ((originalOnlySets >> set) & 1) == 0;
  };
  mySerum.flags &= 0b11111100;
  uint16_t* pfr;
  uint16_t* prot;
  uint16_t* prt;
  uint32_t* cshft;
  uint16_t* pSceneBackgroundFrame;
  if (mySerum.frame32) mySerum.width32 = 0;
  if (mySerum.frame64) mySerum.width64 = 0;
  uint8_t isdynapix[256 * 64];
  const bool renderExtra =
      isextrarequested && (!isoriginalfallbackrequested || isextra);
  // In layer mode the SD pass always runs: it is the scaled layer's source
  // even when the caller never asked for the 32p plane.
  const bool renderOriginal = layerMode || isoriginalrequested ||
                              (isoriginalfallbackrequested && !isextra);
  // Static SD content is pure waste when HD statics will cover it. Render it
  // only when it will actually be read: as the scaled layer (no HD statics)
  // or as the caller's own 32p output. The SD statics are ALWAYS rendered,
  // even when HD statics will cover them and the caller never asked for the
  // 32p plane.
  //
  // They are not drawn for their own sake there -- they are the comparison
  // domain for the upscale. Skipping them was an obvious-looking optimization
  // and it caused a real bug: the composite then had to select on an
  // ownership-tagged key, which makes black OUTSIDE the layer (unowned, 0)
  // compare unequal to black INSIDE it (owned, 0x00010000). Scale2x's guard
  // `b == h` is exactly what preserves a glyph pixel sitting on the layer
  // boundary, and that inequality defeated it, shaving the tops off every
  // glyph whose top row coincided with the top of a dynamic zone.
  const bool sdRendersStatics = true;
  // ...and it only belongs to the scaled layer when there are no HD statics.
  const bool sdOwnsStatics = !layerMode || !isextra;
  if (((mySerum.frame32 && g_serumData.fheight == 32) ||
       (mySerum.frame64 && g_serumData.fheight == 64)) &&
      renderOriginal) {
    const uint16_t backgroundId = g_serumData.backgroundIDs[IDfound][0];
    const bool hasBackground = backgroundId < g_serumData.nbackgrounds;
    const uint8_t* frameBackgroundMask = g_serumData.backgroundmask[IDfound];
    const uint16_t* frameBackground =
        hasBackground ? g_serumData.backgroundframes_v2[backgroundId] : nullptr;
    const uint16_t* frameColors = g_serumData.cframes_v2[IDfound];
    const bool frameHasDynamic = IDfound < g_serumData.frameHasDynamic.size() &&
                                 g_serumData.frameHasDynamic[IDfound] > 0;
    const uint8_t* frameDyna =
        frameHasDynamic ? g_serumData.dynamasks[IDfound] : nullptr;
    const uint8_t* frameDynaActive =
        frameHasDynamic ? g_serumData.dynamasks_active[IDfound] : nullptr;
    const uint16_t* frameDynaColors =
        frameHasDynamic ? g_serumData.dyna4cols_v2[IDfound] : nullptr;
    const uint8_t* frameShadowDir =
        frameHasDynamic ? g_serumData.dynashadowsdir[IDfound] : nullptr;
    const uint16_t* frameShadowColor =
        frameHasDynamic ? g_serumData.dynashadowscol[IDfound] : nullptr;
    // create the original res frame
    if (g_serumData.fheight == 32) {
      pfr = mySerum.frame32;
      mySerum.flags |= FLAG_RETURNED_32P_FRAME_OK;
      prot = mySerum.rotationsinframe32;
      mySerum.width32 = g_serumData.fwidth;
      prt = g_serumData.colorrotations_v2[IDfound];
      cshft = colorshifts32;
      pSceneBackgroundFrame = mySerum.frame32;
    } else {
      pfr = mySerum.frame64;
      mySerum.flags |= FLAG_RETURNED_64P_FRAME_OK;
      prot = mySerum.rotationsinframe64;
      mySerum.width64 = g_serumData.fwidth;
      prt = g_serumData.colorrotations_v2[IDfound];
      cshft = colorshifts64;
      pSceneBackgroundFrame = mySerum.frame64;
    }
    DebugLogColorizeFrameV2Assets(
        IDfound, g_debugCurrentInputCrc, false, g_serumData.fwidth,
        g_serumData.fheight, frameColors, frameBackgroundMask, frameBackground,
        frameHasDynamic, frameDyna, frameDynaActive, frameDynaColors, prt,
        backgroundId);
    if (applySceneBackground)
      memcpy(sceneBackgroundFrame, pSceneBackgroundFrame,
             g_serumData.fwidth * g_serumData.fheight * sizeof(uint16_t));
    if (applySceneBackground) {
      sceneBackgroundWidth = g_serumData.fwidth;
      sceneBackgroundHeight = g_serumData.fheight;
    }
    // The picture is the game's frame in front of a background, the frame's
    // image or a scene: the game's content is scaled as on black (see
    // upscaleBackgroundMask). Not for an is256x64 project: its ROM frame is not
    // laid out as this plane is.
    const bool recordRomReference = (applySceneBackground || hasBackground) &&
                                    romFrameForUpscale != NULL &&
                                    !g_serumData.is256x64;
    if (recordRomReference) {
      const size_t pixels = (size_t)g_serumData.fwidth * g_serumData.fheight;
      memcpy(upscaleRomReference, frame, pixels);
      memset(upscaleBackgroundMask, 0, pixels);
      upscaleRomOverride = upscaleRomReference;
    }
    const auto backgroundShows = [&](uint32_t pixel) {
      if (recordRomReference) {
        upscaleRomReference[pixel] = 0;
        upscaleBackgroundMask[pixel] = 1;
      }
    };
    // Draw the background at pixel tk of row tj, column ti: the scene's picture
    // of the step, or the frame's background image with its colour rotation.
    // False where the image is only a placeholder: nothing is drawn, and the
    // caller decides what the pixel shows.
    const auto drawBackground = [&](uint16_t tk) {
      if (applySceneBackground) {
        pfr[tk] = GetSceneBackgroundPixel(ti, tj, g_serumData.fwidth,
                                          g_serumData.fheight);
      } else if (!suppressFrameBackgroundImage) {
        pfr[tk] = frameBackground[tk];
        if (ColorInRotationOnPlane(originalPlaneRotates, IDfound, pfr[tk],
                                   &prot[tk * 2], &prot[tk * 2 + 1], false))
          pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                        (cshft[prot[tk * 2]] + prot[tk * 2 + 1]) %
                            prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
      } else {
        return false;
      }
      backgroundShows(tk);
      return true;
    };
    memset(isdynapix, 0, g_serumData.fheight * g_serumData.fwidth);
    if (layerMode) ResetScaledLayerCoverage();
    for (tj = 0; tj < g_serumData.fheight; tj++) {
      for (ti = 0; ti < g_serumData.fwidth; ti++) {
        uint16_t tk = tj * g_serumData.fwidth + ti;
        // With FLAG_SCENE_REPLACE_DYNAMIC_BLACK the dynamic colour decides
        // inside a zone, not the ROM shade: an unlit pixel whose set gives it
        // a colour keeps that colour instead of showing the background.
        const bool unlitDynamicKeepsColour =
            replaceDynamicBlackContent && frameHasDynamic && frame[tk] == 0 &&
            frameDynaActive[tk] != 0 &&
            frameDynaColors[frameDyna[tk] * g_serumData.nocolors] != 0;
        if (hasBackground && (frame[tk] == 0) &&
            (frameBackgroundMask[tk] > 0) && !unlitDynamicKeepsColour) {
          if (isdynapix[tk] == 0 && sdRendersStatics) {
            if (sdOwnsStatics) MarkScaledLayer(tk);
            // Behind a placeholder the pixel keeps what the plane holds.
            drawBackground(tk);
          }
        } else {
          if (!frameHasDynamic || frameDynaActive[tk] == 0) {
            if (isdynapix[tk] == 0 && sdRendersStatics) {
              if (sdOwnsStatics) MarkScaledLayer(tk);
              const bool replaceStaticPixel =
                  hasBackground && (frameBackgroundMask[tk] > 0) &&
                  (blackOutStaticContent && (frame[tk] > 0));
              if (replaceStaticPixel) {
                pfr[tk] = GetSceneBackgroundPixel(ti, tj, g_serumData.fwidth,
                                                  g_serumData.fheight);
                backgroundShows(tk);
              } else {
                pfr[tk] = frameColors[tk];
                if (ColorInRotationOnPlane(originalPlaneRotates, IDfound,
                                           pfr[tk], &prot[tk * 2],
                                           &prot[tk * 2 + 1], false))
                  pfr[tk] =
                      prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                          (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                              prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
              }
            }
          } else {
            const uint8_t dynacouche = frameDyna[tk];
            bool dynamicBlackSuppressed = false;
            // An unlit pixel that keeps its colour is content like a lit one:
            // it casts the layer's shadow and a shadow may not cover it.
            if (frame[tk] > 0 || unlitDynamicKeepsColour) {
              const uint16_t dynamicColor =
                  frameDynaColors[dynacouche * g_serumData.nocolors +
                                  frame[tk]];
              if (replaceDynamicBlackContent && dynamicColor == 0 &&
                  hasBackground && frameBackgroundMask[tk] > 0) {
                dynamicBlackSuppressed = true;
                // Behind a placeholder the pixel keeps its dynamic colour.
                if (isdynapix[tk] == 0 && !drawBackground(tk))
                  dynamicBlackSuppressed = false;
              }
              if (!dynamicBlackSuppressed) {
                // In layer mode the shadow is only recorded: the extra
                // plane regenerates it from the upscaled glyph, and the
                // picture the upscale reads has to be shadow-free for that to
                // mean anything. ReplayOriginalPlaneShadows() puts it back
                // afterwards for the 32p output.
                CheckDynaShadow(pfr, prot, frameShadowDir, frameShadowColor,
                                dynacouche, isdynapix, ti, tj,
                                g_serumData.fwidth, g_serumData.fheight,
                                /*defer=*/deferSdShadows);
                isdynapix[tk] = 1;
                pfr[tk] = dynamicColor;
                const bool scaled = inScaledLayer(dynacouche);
                if (scaled) MarkScaledLayer(tk);
                if (layerMode && sdDynaLayerMap && scaled) {
                  // Remember which dyna layer this lit pixel belongs to, so
                  // the extra plane can generate its shadow after upscaling.
                  sdDynaLayerMap[tk] = (uint8_t)(dynacouche + 1);
                }
              }
              // A pixel suppressed by FLAG_SCENE_REPLACE_DYNAMIC_BLACK is
              // deliberately left unowned, so the HD background shows
              // through.
            } else if (isdynapix[tk] == 0) {
              pfr[tk] = frameDynaColors[dynacouche * g_serumData.nocolors +
                                        frame[tk]];
              if (inScaledLayer(dynacouche)) MarkScaledLayer(tk);
            }
            if (!dynamicBlackSuppressed)
              prot[tk * 2] = prot[tk * 2 + 1] = 0xffff;
          }
        }
      }
    }
  }
  if (isextra && renderExtra &&
      ((mySerum.frame32 && g_serumData.fheight_extra == 32) ||
       (mySerum.frame64 && g_serumData.fheight_extra == 64)) &&
      isextrarequested) {
    const uint16_t backgroundId = g_serumData.backgroundIDs[IDfound][0];
    const bool hasBackground = backgroundId < g_serumData.nbackgrounds;
    const uint8_t* frameBackgroundMaskExtra =
        g_serumData.backgroundmask_extra[IDfound];
    const uint16_t* frameBackgroundExtra =
        hasBackground ? g_serumData.backgroundframes_v2_extra[backgroundId]
                      : nullptr;
    const uint16_t* frameColorsExtra = g_serumData.cframes_v2_extra[IDfound];
    // The SD dynamic mask, projected per HD pixel below. In layer mode the
    // scaled layer paints the dynamic content, so this pass must render what
    // lies BEHIND it rather than trying to reproduce its footprint.
    const bool sdHasDynamic = IDfound < g_serumData.frameHasDynamic.size() &&
                              g_serumData.frameHasDynamic[IDfound] > 0;
    const uint8_t* sdDynaActive = (layerMode && sdHasDynamic)
                                      ? g_serumData.dynamasks_active[IDfound]
                                      : nullptr;
    // A zone of an original-only set is not underlay: nothing paints over it.
    const uint8_t* sdDyna = (sdDynaActive && originalOnlySets != 0)
                                ? g_serumData.dynamasks[IDfound]
                                : nullptr;
    // In layer mode the HD dynamic data is ignored outright: all dynamic
    // content comes from the SD pass and is composited on top. Forcing this
    // false makes every dynamic pixel take the static path here, which is
    // exactly the underlay the composite needs where Scale2x rounds a pixel
    // away.
    const bool frameHasDynamicExtra =
        !layerMode && IDfound < g_serumData.frameHasDynamicExtra.size() &&
        g_serumData.frameHasDynamicExtra[IDfound] > 0;
    const uint8_t* frameDynaExtra =
        frameHasDynamicExtra ? g_serumData.dynamasks_extra[IDfound] : nullptr;
    const uint8_t* frameDynaExtraActive =
        frameHasDynamicExtra ? g_serumData.dynamasks_extra_active[IDfound]
                             : nullptr;
    const uint16_t* frameDynaColorsExtra =
        frameHasDynamicExtra ? g_serumData.dyna4cols_v2_extra[IDfound]
                             : nullptr;
    const uint8_t* frameShadowDirExtra =
        frameHasDynamicExtra ? g_serumData.dynashadowsdir_extra[IDfound]
                             : nullptr;
    const uint16_t* frameShadowColorExtra =
        frameHasDynamicExtra ? g_serumData.dynashadowscol_extra[IDfound]
                             : nullptr;
    // create the extra res frame
    // A native extra plane supersedes any previously derived one.
    extraPlaneIsDerived = false;
    if (g_serumData.fheight_extra == 32) {
      pfr = mySerum.frame32;
      mySerum.flags |= FLAG_RETURNED_32P_FRAME_OK;
      prot = mySerum.rotationsinframe32;
      mySerum.width32 = g_serumData.fwidth_extra;
      prt = g_serumData.colorrotations_v2_extra[IDfound];
      cshft = colorshifts32;
      pSceneBackgroundFrame = mySerum.frame32;
    } else {
      pfr = mySerum.frame64;
      mySerum.flags |= FLAG_RETURNED_64P_FRAME_OK;
      prot = mySerum.rotationsinframe64;
      mySerum.width64 = g_serumData.fwidth_extra;
      prt = g_serumData.colorrotations_v2_extra[IDfound];
      cshft = colorshifts64;
      pSceneBackgroundFrame = mySerum.frame64;
    }
    DebugLogColorizeFrameV2Assets(
        IDfound, g_debugCurrentInputCrc, true, g_serumData.fwidth_extra,
        g_serumData.fheight_extra, frameColorsExtra, frameBackgroundMaskExtra,
        frameBackgroundExtra, frameHasDynamicExtra, frameDynaExtra,
        frameDynaExtraActive, frameDynaColorsExtra, prt, backgroundId);
    if (applySceneBackground)
      memcpy(sceneBackgroundFrame, pSceneBackgroundFrame,
             g_serumData.fwidth_extra * g_serumData.fheight_extra *
                 sizeof(uint16_t));
    if (applySceneBackground) {
      sceneBackgroundWidth = g_serumData.fwidth_extra;
      sceneBackgroundHeight = g_serumData.fheight_extra;
    }
    // Draw the background at pixel tk of row tj, column ti, as the original
    // plane's pass does with its own (drawBackground there). Nothing is
    // upscaled from this plane, so nothing is marked.
    const auto drawBackgroundExtra = [&](uint16_t tk) {
      if (applySceneBackground) {
        pfr[tk] = GetSceneBackgroundPixel(ti, tj, g_serumData.fwidth_extra,
                                          g_serumData.fheight_extra);
      } else if (!suppressFrameBackgroundImage) {
        pfr[tk] = frameBackgroundExtra[tk];
        if (ColorInRotationOnPlane(extraPlaneRotates, IDfound, pfr[tk],
                                   &prot[tk * 2], &prot[tk * 2 + 1], true))
          pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                        (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                            prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
      } else {
        return false;
      }
      return true;
    };
    memset(isdynapix, 0, g_serumData.fheight_extra * g_serumData.fwidth_extra);
    const bool upscaleExtra = ExtraPlaneNeedsUpscaling();
    const bool extraIsNative = ExtraPlaneIsNative();
    for (tj = 0; tj < g_serumData.fheight_extra; tj++) {
      for (ti = 0; ti < g_serumData.fwidth_extra; ti++) {
        uint16_t tk = tj * g_serumData.fwidth_extra + ti;
        // The ROM frame normally has the original plane's geometry, so the
        // source shade for this extra-plane pixel has to be scaled. Unless
        // this plane is the one with the ROM frame's own geometry: then it is
        // simply that pixel.
        const uint8_t srcShade =
            extraIsNative  ? frame[tk]
            : upscaleExtra ? SampleUpscaled2x(frame, g_serumData.fwidth,
                                              g_serumData.fheight, ti, tj)
                           : frame[tj * 2 * g_serumData.fwidth + ti * 2];

        // A pixel whose SD source is inside a dynamic zone is underlay: the
        // layer will paint over it. Deciding it by srcShade instead makes
        // this pass stamp cframes_v2_extra (often black) in the glyph
        // footprint, computed by Scale2x on the SHADE field -- while the
        // composite rounds the glyph by Scale2x on the COLOUR key. The two
        // footprints disagree, and every disagreement leaves a black pixel
        // inside the glyph.
        const size_t srcPixel =
            (size_t)(tj >> 1) * g_serumData.fwidth + (ti >> 1);
        const bool srcIsDynamicZone =
            sdDynaActive && sdDynaActive[srcPixel] != 0 &&
            (!sdDyna || inScaledLayer(sdDyna[srcPixel]));
        // Same rule as the original-resolution pass. In layer mode
        // frameHasDynamicExtra is false and the scaled layer carries it.
        const bool unlitDynamicKeepsColour =
            replaceDynamicBlackContent && frameHasDynamicExtra &&
            srcShade == 0 && frameDynaExtraActive[tk] != 0 &&
            frameDynaColorsExtra[frameDynaExtra[tk] * g_serumData.nocolors] !=
                0;
        if (hasBackground && (srcShade == 0 || srcIsDynamicZone) &&
            (frameBackgroundMaskExtra[tk] > 0) && !unlitDynamicKeepsColour) {
          // Behind a placeholder the pixel keeps what the plane holds.
          if (isdynapix[tk] == 0) drawBackgroundExtra(tk);
        } else {
          if (!frameHasDynamicExtra || frameDynaExtraActive[tk] == 0) {
            if (isdynapix[tk] == 0) {
              const bool replaceStaticPixel =
                  hasBackground && (frameBackgroundMaskExtra[tk] > 0) &&
                  (blackOutStaticContent && (srcShade > 0));
              if (replaceStaticPixel) {
                pfr[tk] =
                    GetSceneBackgroundPixel(ti, tj, g_serumData.fwidth_extra,
                                            g_serumData.fheight_extra);
              } else {
                pfr[tk] = frameColorsExtra[tk];
                if (ColorInRotationOnPlane(extraPlaneRotates, IDfound, pfr[tk],
                                           &prot[tk * 2], &prot[tk * 2 + 1],
                                           true)) {
                  pfr[tk] =
                      prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                          (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                              prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
                }
              }
            }
          } else {
            const uint8_t dynacouche = frameDynaExtra[tk];
            bool dynamicBlackSuppressed = false;
            if (srcShade > 0 || unlitDynamicKeepsColour) {
              const uint16_t dynamicColor =
                  frameDynaColorsExtra[dynacouche * g_serumData.nocolors +
                                       srcShade];
              if (replaceDynamicBlackContent && dynamicColor == 0 &&
                  hasBackground && frameBackgroundMaskExtra[tk] > 0) {
                dynamicBlackSuppressed = true;
                // Behind a placeholder the pixel keeps its dynamic colour.
                if (isdynapix[tk] == 0 && !drawBackgroundExtra(tk))
                  dynamicBlackSuppressed = false;
              }
              if (!dynamicBlackSuppressed) {
                CheckDynaShadow(pfr, prot, frameShadowDirExtra,
                                frameShadowColorExtra, dynacouche, isdynapix,
                                ti, tj, g_serumData.fwidth_extra,
                                g_serumData.fheight_extra);
                isdynapix[tk] = 1;
                pfr[tk] = dynamicColor;
              }
            } else if (isdynapix[tk] == 0)
              pfr[tk] = frameDynaColorsExtra[dynacouche * g_serumData.nocolors +
                                             srcShade];
            if (!dynamicBlackSuppressed)
              prot[tk * 2] = prot[tk * 2 + 1] = 0xffff;
          }
        }
      }
    }
  }

  if (layerMode) {
    // Composite the scaled layer over whatever the HD pass left standing.
    // Always through the mask, even with no HD statics to composite over.
    //
    // The mask does not "cover everything" on such a frame, which is what an
    // earlier version of this assumed: the SD dynamic shadows are drawn into
    // the 32p plane deliberately unowned, because the extra plane regenerates
    // them from the upscaled glyph. Taking the maskless path composited those
    // SD shadows after all, and left hdDynaLayerMap empty so nothing
    // regenerated -- so the shadows on a frame without HD statics were scaled
    // copies of the 32p ones, and shadow-offset did nothing at all to them.
    //
    // Done here, at the end of the call, rather than after sprites: a
    // background-scene pass snapshots the output plane into
    // sceneBackgroundFrame before its own pixel loop, so the plane has to be
    // complete by the time Colorize_Framev2 returns.
    //
    // Unless the picture it would read has not changed since the extra plane
    // was derived from it, and there is no HD content to composite over -- see
    // lastUpscaledSdCrc. Then the plane still holds the answer and is left
    // alone, shadows and all.
    const uint32_t sdCrc =
        mySerum.frame32
            ? crc32_fast((uint8_t*)mySerum.frame32,
                         (uint32_t)((size_t)g_serumData.fwidth *
                                    g_serumData.fheight * sizeof(uint16_t)))
            : 0;
    const bool reuseExtraPlane =
        !isextra && lastUpscaledSdValid && sdCrc == lastUpscaledSdCrc &&
        mySerum.frame32 && mySerum.frame64 &&
        allocatedPlaneWidth64 == g_serumData.fwidth * 2;
    if (reuseExtraPlane) {
      ++extraPlaneReuseCount;
      // Advertise what is already there. The upscale would have done this, and
      // the caller must not be told the plane is absent because it was reused.
      extraPlaneIsDerived = true;
      masterPlaneWidth32 = g_serumData.fwidth;
      mySerum.flags |= FLAG_RETURNED_64P_FRAME_OK;
      mySerum.width64 = g_serumData.fwidth * 2;
      if (!originalPlaneRequestedByCaller) {
        mySerum.flags &= ~FLAG_RETURNED_32P_FRAME_OK;
        mySerum.width32 = 0;
      }
    } else {
      UpscaleOriginalPlaneIntoExtra(false, /*onlyCoveredPixels=*/true);
      if (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) {
        GenerateExtraPlaneShadows(IDfound);
      }
      // Only a derived plane can be reused; one composited over HD content is
      // reproduced by the HD pass every frame and has nothing to keep.
      lastUpscaledSdValid = extraPlaneIsDerived;
      lastUpscaledSdCrc = sdCrc;
    }
    // The extra plane is finished, so the 32p plane can have its shadows
    // back. Before the upscale would have put them in the picture it reads.
    //
    // Also for a caller that never sees the 32p plane. A sprite composites
    // its whole region out of that plane, and the frame's shadows inside the
    // region reach the extra plane that way: the composite replaces the ones
    // GenerateExtraPlaneShadows() put there. Without the replay it replaced
    // them with nothing, so a 64p-only request lost every frame shadow that
    // fell inside a sprite's rectangle while a 32p|64p request kept it.
    if (deferSdShadows) ReplayOriginalPlaneShadows();
    // Sprites render next and each scopes the mask to itself; remember what
    // the frame owns so they can restore it rather than lose it.
    if (frameLayerCoverage && scaledLayerCoverage) {
      memcpy(frameLayerCoverage, scaledLayerCoverage,
             (size_t)g_serumData.fwidth * g_serumData.fheight);
    }
    // Everything needed to reproduce a rendering report: which path the frame
    // took, how much of it the scaled layer owned, and the active settings.
    // Without this an author's screenshot cannot be tied back to a frame.
    if (DebugTraceAllInputsEnabled() ||
        (DebugFrameTracingRequested() &&
         DebugTraceMatches(g_debugCurrentInputCrc, IDfound))) {
      uint32_t owned = 0;
      if (scaledLayerCoverage) {
        const size_t px = (size_t)g_serumData.fwidth * g_serumData.fheight;
        for (size_t i = 0; i < px; ++i)
          if (scaledLayerCoverage[i]) ++owned;
      }
      Log("Serum debug layer: frameId=%u inputCrc=%u path=%s hdStatics=%s "
          "ownedSdPixels=%u of %u width32=%u width64=%u algo=%s "
          "shadowOffset=%s keptPlanes=%u",
          IDfound, g_debugCurrentInputCrc,
          reuseExtraPlane ? "kept-extra-plane"
                          : (extraPlaneIsDerived ? "whole-frame-upscale"
                                                 : "layer-composite"),
          isextra ? "yes" : "no", owned,
          (uint32_t)(g_serumData.fwidth * g_serumData.fheight), mySerum.width32,
          mySerum.width64, ScalingAlgorithmName(),
          shadowOffsetModeRuntime == SERUM_SHADOW_OFFSET_PROPORTIONAL
              ? "proportional"
              : "native",
          extraPlaneReuseCount);
    }
  }
}

// One colour of a sprite: from the array serum_accel::SpriteColourArray()
// returned, or from the store where it returned null.
template <typename Store>
static inline uint16_t SpriteColourAt(const uint16_t* fetched, Store& store,
                                      uint16_t sprite, uint32_t index) {
  return fetched ? fetched[index] : store[sprite][index];
}

// ofx, ofy: how far the sprite was moved from where it was found
// (SerumSpriteOffset); its dynamic pixels take the ROM shades from there.
void Colorize_Spritev2(uint8_t* oframe, uint16_t nosprite, uint16_t frx,
                       uint16_t fry, uint16_t spx, uint16_t spy, uint16_t wid,
                       uint16_t hei, uint32_t IDfound, int16_t ofx = 0,
                       int16_t ofy = 0) {
  uint16_t *pfr, *prot;
  uint16_t* prt;
  uint32_t* cshft;
  const bool traceSprite = DebugSpriteVerboseEnabled() &&
                           DebugTraceMatches(g_debugCurrentInputCrc, IDfound);
  const bool hasOpaque = g_serumData.spriteoriginal_opaque.hasData(nosprite);
  const bool hasDynaActive =
      g_serumData.dynaspritemasks_active.hasData(nosprite);
  const bool hasDyna = g_serumData.dynaspritemasks.hasData(nosprite);
  const bool hasColor = g_serumData.spritecolored.hasData(nosprite);
  const bool hasColorExtra = g_serumData.spritecolored_extra.hasData(nosprite);
  // Layer mode: dynamic sprite content is rendered at SD with everything else
  // and upscaled once; only genuinely HD-authored static art is drawn
  // natively.
  const bool layerMode = upscaleExtraFromOriginal;
  // See ColorInRotationOnPlane().
  const bool originalPlaneRotates =
      serum_accel::PlaneMayRotate(g_serumData, IDfound, false);
  const bool extraPlaneRotates =
      serum_accel::PlaneMayRotate(g_serumData, IDfound, true);
  const bool spriteHasHdArt =
      hasColorExtra && g_serumData.spritemask_extra_opaque.hasData(nosprite);
  if (!hasOpaque) {
    if (traceSprite) {
      Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
          "spriteId=%u "
          "reason=missing-base-opaque-sidecar",
          IDfound, g_debugCurrentInputCrc, nosprite);
    }
    return;
  }
  const uint8_t* spriteOpaque = g_serumData.spriteoriginal_opaque[nosprite];
  const uint8_t* spriteDyna =
      hasDyna ? g_serumData.dynaspritemasks[nosprite] : nullptr;
  const uint8_t* spriteDynaActive =
      hasDynaActive ? g_serumData.dynaspritemasks_active[nosprite] : nullptr;
  if (hasDyna != hasDynaActive || (hasDyna && spriteDyna == nullptr) ||
      (hasDynaActive && spriteDynaActive == nullptr)) {
    if (traceSprite) {
      Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
          "spriteId=%u "
          "reason=inconsistent-base-dynamic-sidecars hasDyna=%s "
          "hasDynaActive=%s ptrDyna=%s ptrDynaActive=%s",
          IDfound, g_debugCurrentInputCrc, nosprite, hasDyna ? "true" : "false",
          hasDynaActive ? "true" : "false", spriteDyna ? "true" : "false",
          spriteDynaActive ? "true" : "false");
    }
    return;
  }
  if (traceSprite) {
    Log("Serum debug sprite render source: frameId=%u inputCrc=%u "
        "spriteId=%u "
        "frame=(%u,%u) sprite=(%u,%u) size=%ux%u hasOpaque=%s hasColor=%s "
        "hasDyna=%s hasDynaActive=%s hasExtraColor=%s",
        IDfound, g_debugCurrentInputCrc, nosprite, frx, fry, spx, spy, wid, hei,
        hasOpaque ? "true" : "false", hasColor ? "true" : "false",
        hasDyna ? "true" : "false", hasDynaActive ? "true" : "false",
        hasColorExtra ? "true" : "false");
  }
  if (layerMode && scaledLayerCoverage) {
    // Scope the mask to this sprite so its composite cannot re-paint an
    // earlier sprite's pixels over later HD art.
    for (uint16_t ty = 0; ty < hei; ty++) {
      const uint32_t row = (uint32_t)(fry + ty) * g_serumData.fwidth + frx;
      if (fry + ty >= g_serumData.fheight) break;
      const size_t run =
          (frx + wid <= g_serumData.fwidth) ? wid : g_serumData.fwidth - frx;
      if (frameLayerCoverage) {
        memcpy(scaledLayerCoverage + row, frameLayerCoverage + row, run);
      } else {
        memset(scaledLayerCoverage + row, 0, run);
      }
    }
    scaledLayerHasCoverage = false;
  }
  // Was the 32p plane rendered for this frame? FLAG_RETURNED_32P_FRAME_OK
  // cannot answer that in layer mode. The flag is what the caller is told,
  // and for a caller that asked for the 64p plane only the frame composite
  // takes it back as soon as the plane has been upscaled. Sprites draw after
  // that, and they reach the extra plane through the 32p one: a sprite pass
  // that asked the flag found the plane "absent", drew nothing, and the
  // sprite never appeared -- or, with HD art, appeared without its dynamic
  // pixels. In layer mode Colorize_Framev2() always renders the plane, as the
  // scaled layer's source, so the mode itself is the answer.
  const bool originalPlaneRendered =
      (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) != 0 ||
      (layerMode && mySerum.frame32 != NULL);
  if ((originalPlaneRendered && g_serumData.fheight == 32) ||
      ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) &&
       g_serumData.fheight == 64)) {
    if (g_serumData.fheight == 32) {
      pfr = mySerum.frame32;
      prot = mySerum.rotationsinframe32;
      prt = g_serumData.colorrotations_v2[IDfound];
      cshft = colorshifts32;
    } else {
      pfr = mySerum.frame64;
      prot = mySerum.rotationsinframe64;
      prt = g_serumData.colorrotations_v2[IDfound];
      cshft = colorshifts64;
    }
    // See SpriteColourAt().
    const uint16_t* spriteColors =
        hasColor
            ? serum_accel::SpriteColourArray(
                  g_serumData, serum_accel::SpriteColours::Colored, nosprite)
            : nullptr;
    const uint16_t* spriteDynaColors =
        hasDynaActive
            ? serum_accel::SpriteColourArray(
                  g_serumData, serum_accel::SpriteColours::Dynamic, nosprite)
            : nullptr;
    for (uint16_t tj = 0; tj < hei; tj++) {
      for (uint16_t ti = 0; ti < wid; ti++) {
        uint16_t tk = (fry + tj) * g_serumData.fwidth + frx + ti;
        uint32_t tl = (tj + spy) * MAX_SPRITE_WIDTH + ti + spx;
        if (spriteOpaque[tl] > 0) {
          // A sprite with HD artwork contributes only its DYNAMIC pixels to
          // the scaled layer; its static art is drawn natively at 64p on top.
          // A sprite without HD artwork contributes everything.
          if (layerMode &&
              (!spriteHasHdArt || (hasDynaActive && spriteDynaActive[tl] != 0)))
            MarkScaledLayer(tk);
          // The sprite covers the background here: its pixel is content, and
          // the upscale judges it on the ROM frame (see upscaleBackgroundMask).
          if (upscaleRomOverride == upscaleRomReference &&
              upscaleBackgroundMask[tk]) {
            upscaleBackgroundMask[tk] = 0;
            if (romFrameForUpscale)
              upscaleRomReference[tk] = romFrameForUpscale[tk];
          }
          if (!hasColor) {
            if (traceSprite) {
              Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
                  "spriteId=%u reason=missing-base-color",
                  IDfound, g_debugCurrentInputCrc, nosprite);
            }
            return;
          }
          if (!hasDynaActive || spriteDynaActive[tl] == 0) {
            pfr[tk] = SpriteColourAt(spriteColors, g_serumData.spritecolored,
                                     nosprite, tl);
            if (ColorInRotationOnPlane(originalPlaneRotates, IDfound, pfr[tk],
                                       &prot[tk * 2], &prot[tk * 2 + 1], false))
              pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                            (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                                prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
          } else {
            const uint8_t dynacouche = spriteDyna[tl];
            pfr[tk] = SpriteColourAt(
                spriteDynaColors, g_serumData.dynasprite4cols, nosprite,
                dynacouche * g_serumData.nocolors +
                    oframe[(fry + tj - ofy) * g_serumData.fwidth + frx + ti -
                           ofx]);
            if (ColorInRotationOnPlane(originalPlaneRotates, IDfound, pfr[tk],
                                       &prot[tk * 2], &prot[tk * 2 + 1], false))
              pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                            (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                                prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
          }
        }
      }
    }
    if (traceSprite) {
      Log("Serum debug sprite render result: frameId=%u inputCrc=%u "
          "spriteId=%u plane=base rendered=true",
          IDfound, g_debugCurrentInputCrc, nosprite);
    }
  }
  if (layerMode) {
    // Pass 3 for this sprite: its scaled pixels land now, so the HD art below
    // draws on top of them.
    CompositeSpriteScaledLayer(frx, fry, wid, hei);
  }
  if (((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) &&
       g_serumData.fheight_extra == 32) ||
      ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) &&
       g_serumData.fheight_extra == 64)) {
    const bool hasExtraOpaque =
        g_serumData.spritemask_extra_opaque.hasData(nosprite);
    const bool hasExtraDynaActive =
        g_serumData.dynaspritemasks_extra_active.hasData(nosprite);
    const bool hasExtraDyna =
        g_serumData.dynaspritemasks_extra.hasData(nosprite);
    if (!hasExtraOpaque || (layerMode && !spriteHasHdArt)) {
      if (traceSprite) {
        Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
            "spriteId=%u reason=no-hd-art-scaled-layer-owns-it",
            IDfound, g_debugCurrentInputCrc, nosprite);
      }
      // Not an error in layer mode: this sprite simply lives in the scaled
      // layer. Skip only this sprite, never the rest of the frame.
      return;
    }
    // HD sprite art lands in the extra plane after the frame composite, so
    // from here on the plane is no longer a pure function of the SD picture:
    // a later frame with an identical SD picture must re-derive rather than
    // keep it, or this art stays behind after the sprite moves or goes away.
    // Sprite detection reads the ROM frame, which is exactly what differs in
    // the case the reuse rule exists for.
    ExtraPlaneNoLongerDerived();
    const uint8_t* spriteExtraOpaque =
        g_serumData.spritemask_extra_opaque[nosprite];
    const uint8_t* spriteExtraDyna =
        hasExtraDyna ? g_serumData.dynaspritemasks_extra[nosprite] : nullptr;
    const uint8_t* spriteExtraDynaActive =
        hasExtraDynaActive ? g_serumData.dynaspritemasks_extra_active[nosprite]
                           : nullptr;
    if (hasExtraDyna != hasExtraDynaActive ||
        (hasExtraDyna && spriteExtraDyna == nullptr) ||
        (hasExtraDynaActive && spriteExtraDynaActive == nullptr)) {
      if (traceSprite) {
        Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
            "spriteId=%u reason=inconsistent-extra-dynamic-sidecars "
            "hasDyna=%s hasDynaActive=%s ptrDyna=%s ptrDynaActive=%s",
            IDfound, g_debugCurrentInputCrc, nosprite,
            hasExtraDyna ? "true" : "false",
            hasExtraDynaActive ? "true" : "false",
            spriteExtraDyna ? "true" : "false",
            spriteExtraDynaActive ? "true" : "false");
      }
      return;
    }
    uint16_t thei, twid, tfrx, tfry, tspy, tspx;
    const bool upscaleExtra = ExtraPlaneNeedsUpscaling();
    if (g_serumData.fheight_extra == 32) {
      pfr = mySerum.frame32;
      prot = mySerum.rotationsinframe32;
      thei = hei / 2;
      twid = wid / 2;
      tfrx = frx / 2;
      tfry = fry / 2;
      tspx = spx / 2;
      tspy = spy / 2;
      prt = g_serumData.colorrotations_v2_extra[IDfound];
      cshft = colorshifts32;
    } else {
      pfr = mySerum.frame64;
      prot = mySerum.rotationsinframe64;
      thei = hei * 2;
      twid = wid * 2;
      tfrx = frx * 2;
      tfry = fry * 2;
      tspx = spx * 2;
      tspy = spy * 2;
      prt = g_serumData.colorrotations_v2_extra[IDfound];
      cshft = colorshifts64;
    }
    // An extra plane with the ROM frame's own geometry takes the sprite where
    // it was found and as large as it was found: its sprite arrays line up
    // with `spriteoriginal` pixel for pixel.
    const bool extraIsNative = ExtraPlaneIsNative();
    if (extraIsNative) {
      thei = hei;
      twid = wid;
      tfrx = frx;
      tfry = fry;
      tspx = spx;
      tspy = spy;
    }
    const uint16_t* spriteExtraColors =
        hasColorExtra ? serum_accel::SpriteColourArray(
                            g_serumData,
                            serum_accel::SpriteColours::ColoredExtra, nosprite)
                      : nullptr;
    const uint16_t* spriteExtraDynaColors =
        hasExtraDynaActive
            ? serum_accel::SpriteColourArray(
                  g_serumData, serum_accel::SpriteColours::DynamicExtra,
                  nosprite)
            : nullptr;
    for (uint16_t tj = 0; tj < thei; tj++) {
      for (uint16_t ti = 0; ti < twid; ti++) {
        uint16_t tk = (tfry + tj) * g_serumData.fwidth_extra + tfrx + ti;
        const uint32_t spritePixel = (tj + tspy) * MAX_SPRITE_WIDTH + ti + tspx;
        if (spriteExtraOpaque[spritePixel] > 0) {
          if (!hasColorExtra) {
            if (traceSprite) {
              Log("Serum debug sprite render skip: frameId=%u inputCrc=%u "
                  "spriteId=%u reason=missing-extra-color",
                  IDfound, g_debugCurrentInputCrc, nosprite);
            }
            return;
          }
          // Which pixels count as dynamic is decided by the SD mask in layer
          // mode, never by the HD one.
          //
          // The two disagree, and a pixel that falls in the gap is drawn by
          // NEITHER layer: static in the SD mask, so the scaled layer never
          // claimed it (see MarkScaledLayer above), and dynamic in the HD
          // mask, so this pass skips it. It stays black. Authors hit this
          // with digit sprites whose dark outline is static at SD but marked
          // dynamic in the HD mask -- the outline, which reads as the digit's
          // shadow, simply vanished at 64p while looking right at 32p.
          //
          // Deciding from the SD mask is also just rule 5 again: all dynamic
          // matching belongs on the SD original, and dynaspritemasks_extra is
          // ignored exactly like dynamasks_extra.
          bool spritePixelIsDynamic;
          if (layerMode) {
            const uint32_t sdSpritePixel =
                upscaleExtra
                    ? ((tj + tspy) / 2) * MAX_SPRITE_WIDTH + (ti + tspx) / 2
                    : ((tj + tspy) * 2) * MAX_SPRITE_WIDTH + (ti + tspx) * 2;
            spritePixelIsDynamic =
                hasDynaActive && spriteDynaActive[sdSpritePixel] != 0;
          } else {
            spritePixelIsDynamic =
                hasExtraDynaActive && spriteExtraDynaActive[spritePixel] != 0;
          }
          // In layer mode the sprite's dynamic pixels were composited from
          // the scaled layer already; leave them alone so that content shows.
          if (layerMode && spritePixelIsDynamic) continue;
          if (!spritePixelIsDynamic) {
            pfr[tk] = SpriteColourAt(
                spriteExtraColors, g_serumData.spritecolored_extra, nosprite,
                (tj + tspy) * MAX_SPRITE_WIDTH + ti + tspx);
            if (ColorInRotationOnPlane(extraPlaneRotates, IDfound, pfr[tk],
                                       &prot[tk * 2], &prot[tk * 2 + 1], true))
              pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                            (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                                prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
          } else {
            const uint8_t dynacouche = spriteExtraDyna[spritePixel];
            // Same original-resolution source frame as in Colorize_Framev2,
            // addressed through the sprite's extra-plane position.
            // A moved sprite reads them where it was found.
            const uint8_t srcShade =
                extraIsNative
                    ? oframe[(tfry + tj - ofy) * g_serumData.fwidth_extra +
                             tfrx + ti - ofx]
                : upscaleExtra
                    ? SampleUpscaled2x(oframe, g_serumData.fwidth,
                                       g_serumData.fheight, tfrx + ti - 2 * ofx,
                                       tfry + tj - 2 * ofy)
                    : oframe[(tj * 2 + fry - ofy) * g_serumData.fwidth +
                             ti * 2 + frx - ofx];
            pfr[tk] = SpriteColourAt(
                spriteExtraDynaColors, g_serumData.dynasprite4cols_extra,
                nosprite, dynacouche * g_serumData.nocolors + srcShade);
            if (ColorInRotationOnPlane(extraPlaneRotates, IDfound, pfr[tk],
                                       &prot[tk * 2], &prot[tk * 2 + 1], true))
              pfr[tk] = prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION + 2 +
                            (prot[tk * 2 + 1] + cshft[prot[tk * 2]]) %
                                prt[prot[tk * 2] * MAX_LENGTH_COLOR_ROTATION]];
          }
        }
      }
    }
    if (traceSprite) {
      Log("Serum debug sprite render result: frameId=%u inputCrc=%u "
          "spriteId=%u plane=extra rendered=true",
          IDfound, g_debugCurrentInputCrc, nosprite);
    }
  }
}

void Copy_Frame_Palette(uint32_t nofr) {
  memcpy(mySerum.palette, g_serumData.cpal[nofr], g_serumData.nccolors * 3);
}

SERUM_API void Serum_SetIgnoreUnknownFramesTimeout(uint16_t milliseconds) {
  SERUM_API_GUARD_START("Serum_SetIgnoreUnknownFramesTimeout")
  ignoreUnknownFramesTimeout = milliseconds;
  SERUM_API_GUARD_END_VOID("Serum_SetIgnoreUnknownFramesTimeout")
}

SERUM_API void Serum_SetMaximumUnknownFramesToSkip(uint8_t maximum) {
  SERUM_API_GUARD_START("Serum_SetMaximumUnknownFramesToSkip")
  maxFramesToSkip = maximum;
  SERUM_API_GUARD_END_VOID("Serum_SetMaximumUnknownFramesToSkip")
}

SERUM_API uint8_t Serum_GetScalingAlgorithm(void) {
  SERUM_API_GUARD_START("Serum_GetScalingAlgorithm")
  // A real machine renders with line doubling whatever the colorization
  // selected to save memory and improve performance.
  if (is_real_machine()) return (uint8_t)SERUM_SCALING_LINE_DOUBLING;
  // Report what the colorization asks for, not what this load ended up using.
  // runtimeScalingAlgorithm is additionally forced off when there is no 2x
  // extra plane to render into, but a caller scaling the finished frame for
  // its own display still has to honour the authored choice in exactly that
  // case.
  return g_serumData.scalingAlgorithm;
  SERUM_API_GUARD_END("Serum_GetScalingAlgorithm",
                      (uint8_t)SERUM_SCALING_SCALE2X)
}

SERUM_API void Serum_SetStandardPalette(const uint8_t* palette,
                                        const int bitDepth) {
  SERUM_API_GUARD_START("Serum_SetStandardPalette")
  int palette_length = (1 << bitDepth) * 3;
  assert(palette_length < PALETTE_SIZE);

  if (palette_length <= PALETTE_SIZE) {
    memcpy(standardPalette, palette, palette_length);
    standardPaletteLength = palette_length;

    // Also populate monochromePaletteV2 with RGB565 converted values
    int num_colors = 1 << bitDepth;
    if (num_colors > 16)
      num_colors = 16;  // Max 16 colors in monochrome palette

    for (int i = 0; i < num_colors; ++i) {
      uint8_t r8 = palette[i * 3 + 0];
      uint8_t g8 = palette[i * 3 + 1];
      uint8_t b8 = palette[i * 3 + 2];

      // Convert RGB888 to RGB565 (5 bits red, 6 bits green, 5 bits blue)
      uint16_t r565 = (r8 >> 3) & 0x1F;
      uint16_t g565 = (g8 >> 2) & 0x3F;
      uint16_t b565 = (b8 >> 3) & 0x1F;

      monochromePaletteV2[i] = (r565 << 11) | (g565 << 5) | b565;
    }
    monochromePaletteV2Length = num_colors;
  }
  SERUM_API_GUARD_END_VOID("Serum_SetStandardPalette")
}

uint32_t Calc_Next_Rotationv2(uint32_t now) {
  uint32_t nextrot = 0xffffffff;
  for (int ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
    // Guard on the table this reads, not on the plane it belongs to. They are
    // allocated together, so this is not a live bug -- but the mismatch reads
    // as if a missing table were handled, and it is not.
    if (mySerum.rotations32 &&
        mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION] > 0 &&
        mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1] > 0) {
      if (colorrotnexttime32[ti] < nextrot) nextrot = colorrotnexttime32[ti];
    }
    if (mySerum.rotations64 &&
        mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION] > 0 &&
        mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1] > 0) {
      if (colorrotnexttime64[ti] < nextrot) nextrot = colorrotnexttime64[ti];
    }
  }
  if (nextrot == 0xffffffff) return 0;
  return nextrot - now;
}

static void StopV2ColorRotations(void) {
  if (mySerum.rotations32) {
    std::memset(
        mySerum.rotations32, 0,
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
  }
  if (mySerum.rotations64) {
    std::memset(
        mySerum.rotations64, 0,
        MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t));
  }
  for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
    colorrotnexttime32[ti] = 0;
    colorrotnexttime64[ti] = 0;
    colorshifts32[ti] = 0;
    colorshifts64[ti] = 0;
  }
}

static bool CaptureMonochromePaletteFromFrameV2(uint32_t frameId) {
  if (g_serumData.nocolors == 0 || g_serumData.nocolors > 16) {
    monochromePaletteV2Length = 0;
    return false;
  }
  // An is256x64 project is rendered from its extra-plane data only, so the
  // palette is that plane's first colour set too. A frame without extra
  // content has none to give.
  if (g_serumData.is256x64 && g_serumData.isextraframe[frameId][0] == 0) {
    monochromePaletteV2Length = 0;
    return false;
  }
  const uint16_t* dyna = (g_serumData.fheight == 32 && !g_serumData.is256x64)
                             ? g_serumData.dyna4cols_v2[frameId]
                             : g_serumData.dyna4cols_v2_extra[frameId];
  if (!dyna) {
    monochromePaletteV2Length = 0;
    return false;
  }
  const uint8_t ncolors = (uint8_t)g_serumData.nocolors;
  for (uint8_t i = 0; i < ncolors; i++) {
    monochromePaletteV2[i] = dyna[i];
  }
  monochromePaletteV2Length = ncolors;
  return true;
}

static bool IsFullBlackFrame(const uint8_t* frame, uint32_t size) {
  if (!frame || size == 0) return false;
  for (uint32_t i = 0; i < size; i++) {
    if (frame[i] != 0) return false;
  }
  return true;
}

static void ConfigureSceneEndHold(uint16_t sceneId, bool interruptable,
                                  uint8_t sceneOptions) {
  sceneEndHoldUntilMs = 0;
  sceneEndHoldDurationMs = 0;
  if ((sceneOptions & FLAG_SCENE_FINISH_MODE_MASK) != 0 || interruptable ||
      !g_serumData.sceneGenerator) {
    return;
  }

  uint32_t holdMs = 0;
  if (g_serumData.sceneGenerator->getSceneEndHoldDurationMs(sceneId, holdMs) &&
      holdMs > 0) {
    sceneEndHoldDurationMs = holdMs;
  }
}

static bool ShouldSuppressFinishedSceneRetrigger(uint32_t triggerId) {
  if (!g_serumData.sceneGenerator || !g_serumData.sceneGenerator->isActive() ||
      triggerId > 0xffff) {
    return false;
  }

  uint16_t frameCount = 0;
  uint16_t durationPerFrame = 0;
  bool interruptable = false;
  bool startImmediately = false;
  uint8_t repeat = 0;
  uint8_t sceneOptions = 0;
  if (!g_serumData.sceneGenerator->getSceneInfo(
          static_cast<uint16_t>(triggerId), frameCount, durationPerFrame,
          interruptable, startImmediately, repeat, sceneOptions)) {
    return false;
  }

  const bool sceneIsBackground =
      (sceneOptions & FLAG_SCENE_AS_BACKGROUND) == FLAG_SCENE_AS_BACKGROUND;
  return startImmediately || sceneIsBackground;
}

static void ForceNormalFrameRefreshAfterSceneEnd(void) {
  // Force Identify_Frame(normal) to emit a concrete frame ID once after
  // scene teardown, even when the underlying DMD frame did not change.
  lastframe_full_crc_normal = 0xffffffff;
}

// What the caller would see of this frame, and what would drive its rotations.
//
// Both planes, because which one the caller reads is its choice, and a frame
// whose 32p picture repeats can still have a different 64p one. The two CRCs
// are mixed rather than added so that a change in one cannot cancel a change
// in the other.
static uint32_t CurrentOutputCrc(void) {
  uint32_t crc = 0;
  if ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.frame32 &&
      mySerum.width32)
    crc =
        crc32_fast((uint8_t*)mySerum.frame32,
                   (uint32_t)((size_t)mySerum.width32 * 32 * sizeof(uint16_t)));
  if ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) && mySerum.frame64 &&
      mySerum.width64)
    crc ^= crc32_fast(
               (uint8_t*)mySerum.frame64,
               (uint32_t)((size_t)mySerum.width64 * 64 * sizeof(uint16_t))) *
           2654435761u;
  return crc;
}

// The rotation tables behind that picture. Two frames can paint identically
// and rotate differently, and the caller has to hear about the second one or
// its colours would never start moving.
static uint32_t CurrentRotationCrc(void) {
  const uint32_t bytes =
      MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * sizeof(uint16_t);
  uint32_t crc = 0;
  if ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.rotations32)
    crc = crc32_fast((uint8_t*)mySerum.rotations32, bytes);
  if ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) && mySerum.rotations64)
    crc ^= crc32_fast((uint8_t*)mySerum.rotations64, bytes) * 2654435761u;
  return crc;
}

// Would announcing this finished frame tell the caller anything it does not
// already have on its display?
//
// `reportable` is everything that makes a frame news whatever it looks like: a
// scene, which has to keep being driven, and a trigger, which is an event in
// itself. Given those, the picture and the rotation tables together decide.
static bool FinishedFrameIsAlreadyOnDisplay(bool reportable, uint32_t outputCrc,
                                            uint32_t rotationCrc) {
  if (!reportable) return false;
  if (!lastReportedOutputValid) return false;
  return outputCrc == lastReportedOutputCrc &&
         rotationCrc == lastReportedRotationCrc;
}

static uint32_t Serum_ColorizeWithMetadatav2Internal(uint8_t* frame,
                                                     bool sceneFrameRequested,
                                                     uint32_t knownFrameId) {
  // return IDENTIFY_NO_FRAME if no new frame detected
  // return 0 if new frame with no rotation detected
  // return > 0 if new frame with rotations detected, the value is the delay
  // before the first rotation in ms
  mySerum.triggerID = 0xffffffff;
  mySerum.frameID = IDENTIFY_NO_FRAME;
  g_debugCurrentInputCrc = 0;
  // Scale2xPreserve consults this to tell a lit source pixel from an unlit
  // one without going through the palette. Valid for this call only; the
  // upscale runs inside it, including once per sprite and once after the
  // sprite loop.
  //
  // A call nested in another (the scene a frame starts, colorized inside the
  // frame's call) gives the outer call's frame back when it returns: the outer
  // call's upscale still has to judge on it.
  struct RomFrameScope {
    const uint8_t* const rom = romFrameForUpscale;
    const uint8_t* const override = upscaleRomOverride;
    ~RomFrameScope() {
      romFrameForUpscale = rom;
      upscaleRomOverride = override;
    }
  } romFrameScope;
  romFrameForUpscale = frame;
  upscaleRomOverride = NULL;
  bool backgroundScenePrimedThisCall = false;
  if (g_profileDynamicHotPaths && !sceneFrameRequested &&
      knownFrameId >= g_serumData.nframes) {
    ++g_profileIncomingFrameCalls;
  }

  // Identify frame unless caller already resolved a concrete frame ID.
  uint32_t frameID = IDENTIFY_NO_FRAME;
  const bool fastRejectNonInterruptableScene =
      !sceneFrameRequested && knownFrameId >= g_serumData.nframes &&
      (!monochromeMode && !monochromePaletteMode) &&
      g_serumData.sceneGenerator->isActive() &&
      (sceneCurrentFrame < sceneFrameCount || sceneEndHoldUntilMs > 0) &&
      !sceneInterruptable;
  if (fastRejectNonInterruptableScene) {
    frameID = IdentifyCriticalTriggerFrame(frame);
    if (frameID == IDENTIFY_NO_FRAME) {
      if (g_profileDynamicHotPaths && !sceneFrameRequested) {
        ++g_profileNoFrameReturns;
      }
      MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
      return IDENTIFY_NO_FRAME;
    }
  }
  if (knownFrameId < g_serumData.nframes) {
    frameID = knownFrameId;
    lastfound = knownFrameId;
    if (sceneFrameRequested) {
      lastfound_scene = knownFrameId;
      first_match_scene = false;
      lastframe_full_crc_scene = 0;
    } else {
      lastfound_normal = knownFrameId;
      first_match_normal = false;
      lastframe_full_crc_normal = 0;
    }
  } else if (frameID != IDENTIFY_NO_FRAME) {
    lastfound = frameID;
    lastfound_normal = frameID;
    first_match_normal = false;
    lastframe_full_crc_normal = 0;
  } else {
    frameID = Identify_Frame(frame, sceneFrameRequested);
  }
  if (DebugInputCrcWanted() && frame && g_serumData.fwidth > 0 &&
      g_serumData.fheight > 0) {
    g_debugCurrentInputCrc = crc32_fast(frame, NativeFramePixels());
  }
  if (DebugTraceAllInputsEnabled()) {
    Log("Serum debug input: api=v2 inputCrc=%u sceneRequested=%s "
        "knownFrameId=%u",
        g_debugCurrentInputCrc, sceneFrameRequested ? "true" : "false",
        knownFrameId);
  }
  uint32_t now = GetMonotonicTimeMs();
  bool rotationIsScene = false;
  // A scene waiting for the next frame starts on any frame but its
  // triggering frame (repeated, or identified as it again: the scene keeps
  // waiting). An interruptable scene starts only on a frame that is not
  // identified itself; an identified frame drops it and is handled as usual
  // below, as is a critical monochrome trigger frame.
  if (scenePendingId >= 0 && !sceneFrameRequested &&
      frameID != IDENTIFY_SAME_FRAME && frameID != scenePendingFrameId) {
    const uint16_t pendingId = static_cast<uint16_t>(scenePendingId);
    scenePendingId = -1;
    const bool identified = frameID != IDENTIFY_NO_FRAME;
    const bool startScene =
        !identified || (!scenePendingInterruptable &&
                        !IsCriticalMonochromeTriggerFrame(frameID));
    if (startScene && StartScene(pendingId, now)) {
      // The trigger was reported with the triggering frame.
      mySerum.triggerID = 0xffffffff;
      DebugLogSceneEvent("start-next-frame", pendingId, sceneCurrentFrame,
                         sceneFrameCount, sceneDurationPerFrame,
                         sceneOptionFlags, sceneInterruptable,
                         sceneStartImmediately, sceneRepeatCount);
      const uint32_t sceneRotationResult = Serum_RenderScene();
      if (sceneRotationResult & FLAG_RETURNED_V2_SCENE) {
        MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
        return sceneRotationResult;
      }
    }
  }
  if (is_real_machine() && !showStatusMessages) {
    showStatusMessages =
        (g_serumData.monochromeTriggerIDs[lastfound][0] > 0xff98 &&
         g_serumData.monochromeTriggerIDs[lastfound][0] < 0xffffffff);
    if (showStatusMessages) ignoreUnknownFramesTimeout = 0x2000;
  }
  if (frameID != IDENTIFY_NO_FRAME && !showStatusMessages) {
    // Black frames can distort a monochrome stream. Example: flashing text in
    // a WPC settings menu. This could trigger a random black frame in the
    // project, if this black frame doesn't have the appropriate monochrome
    // trigger, it would end the monochrome stream and stay stuck on a black
    // frame until a frame in the project is detected again. The code below
    // takes care of that.
    if ((!monochromeMode && !monochromePaletteMode) ||
        !IsFullBlackFrame(frame, NativeFramePixels())) {
      monochromeMode = (g_serumData.monochromeTriggerIDs[lastfound][0] ==
                        MONOCHROME_TRIGGER_ID);
      monochromePaletteMode = false;
      if (g_serumData.monochromeTriggerIDs[lastfound][0] ==
          MONOCHROME_PALETTE_TRIGGER_ID) {
        monochromePaletteMode = CaptureMonochromePaletteFromFrameV2(lastfound);
        monochromeMode = false;
      }
    }
    if (g_serumData.monochromeTriggerIDs[lastfound][0] > 0xff98)
      g_serumData.monochromeTriggerIDs[lastfound][0] = 0xffffffff;

    if ((!monochromeMode && !monochromePaletteMode) &&
        g_serumData.sceneGenerator->isActive() && !sceneFrameRequested &&
        (sceneCurrentFrame < sceneFrameCount || sceneEndHoldUntilMs > 0) &&
        !sceneInterruptable) {
      if (DebugTraceAllInputsEnabled() ||
          (DebugFrameTracingRequested() &&
           DebugTraceMatches(g_debugCurrentInputCrc, lastfound))) {
        Log("Serum debug v2 gate: inputCrc=%u frameId=%u "
            "gate=scene-noninterruptable currentFrame=%u sceneFrameCount=%u "
            "endHoldUntil=%u bypass=%s",
            g_debugCurrentInputCrc, lastfound, sceneCurrentFrame,
            sceneFrameCount, sceneEndHoldUntilMs,
            g_debugBypassSceneGate ? "true" : "false");
      }
      if (!g_debugBypassSceneGate &&
          !IsCriticalMonochromeTriggerFrame(lastfound)) {
        if (keepTriggersInternal ||
            mySerum.triggerID >= PUP_TRIGGER_MAX_THRESHOLD)
          mySerum.triggerID = 0xffffffff;
        // Scene is active and not interruptable
        if (g_profileDynamicHotPaths && !sceneFrameRequested) {
          ++g_profileNoFrameReturns;
        }
        MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
        return IDENTIFY_NO_FRAME;
      }
      if (IsCriticalMonochromeTriggerFrame(lastfound)) {
        DebugLogSceneEvent(
            "stop-critical-monochrome-trigger",
            static_cast<uint16_t>(lastTriggerID), sceneCurrentFrame,
            sceneFrameCount, sceneDurationPerFrame, sceneOptionFlags,
            sceneInterruptable, sceneStartImmediately, sceneRepeatCount);
        sceneFrameCount = 0;
        sceneIsLastForegroundFrame = false;
        sceneIsLastBackgroundFrame = false;
        sceneEndHoldUntilMs = 0;
        sceneEndHoldDurationMs = 0;
        sceneNextFrameAtMs = 0;
        mySerum.rotationtimer = 0;
        ForceNormalFrameRefreshAfterSceneEnd();
      }
    }

    // frame identified
    firstUnknownFrameTimestamp = 0;
    if (maxFramesToSkip) {
      framesSkippedCounter = 0;
    }

    if (frameID == IDENTIFY_SAME_FRAME) {
      if (cromloaded && enabled && lastfound < g_serumData.nframes &&
          DebugIdentifyVerboseEnabled() &&
          DebugTraceMatchesInputCrc(g_debugCurrentInputCrc)) {
        Log("Serum debug identify same-frame: inputCrc=%u lastfound=%u "
            "sceneRequested=%s triggerId=%u",
            g_debugCurrentInputCrc, lastfound,
            sceneFrameRequested ? "true" : "false",
            g_serumData.triggerIDs[lastfound][0]);
      }
      if (cromloaded && enabled && DebugTraceAllInputsEnabled()) {
        Log("Serum debug input result: api=v2 inputCrc=%u result=same-frame "
            "lastfound=%u sceneRequested=%s",
            g_debugCurrentInputCrc, lastfound,
            sceneFrameRequested ? "true" : "false");
      }
      if (keepTriggersInternal ||
          mySerum.triggerID >= PUP_TRIGGER_MAX_THRESHOLD)
        mySerum.triggerID = 0xffffffff;
      if (g_profileDynamicHotPaths && !sceneFrameRequested) {
        ++g_profileSameFrameReturns;
      }
      MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
      return IDENTIFY_SAME_FRAME;
    }

    mySerum.frameID = frameID;
    QueueFrameLights(frameID, now);
    QueueFrameDof(frameID);
    if (DebugTraceAllInputsEnabled()) {
      Log("Serum debug input result: api=v2 inputCrc=%u result=frame "
          "frameId=%u sceneRequested=%s",
          g_debugCurrentInputCrc, frameID,
          sceneFrameRequested ? "true" : "false");
    }
    if (DebugIdentifyVerboseEnabled() &&
        DebugTraceMatches(g_debugCurrentInputCrc, frameID)) {
      Log("Serum debug identify result: inputCrc=%u frameId=%u "
          "sceneRequested=%s triggerId=%u",
          g_debugCurrentInputCrc, frameID,
          sceneFrameRequested ? "true" : "false",
          g_serumData.triggerIDs[lastfound][0]);
    } else if (DebugTraceAllInputsEnabled() && !sceneFrameRequested) {
      Log("Serum debug trigger candidate: inputCrc=%u frameId=%u "
          "triggerId=%u "
          "lastTriggerId=%u",
          g_debugCurrentInputCrc, frameID, g_serumData.triggerIDs[lastfound][0],
          lastTriggerID);
    }
    if (!sceneFrameRequested) {
      memcpy(lastFrame, frame, NativeFramePixels());
      lastFrameId = frameID;
      const uint32_t matchedTriggerId = g_serumData.triggerIDs[lastfound][0];

      if (sceneFrameCount > 0 &&
          (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
              FLAG_SCENE_AS_BACKGROUND &&
          lastTriggerID < MONOCHROME_TRIGGER_ID &&
          matchedTriggerId == lastTriggerID) {
        // New frame has the same Trigger ID, continuing an already running
        // seamless looped scene.
        // Wait for the next rotation to have a smooth transition.
        if (g_profileDynamicHotPaths) {
          ++g_profileSameFrameReturns;
        }
        MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
        return IDENTIFY_SAME_FRAME;
      } else if (sceneIsLastBackgroundFrame &&
                 (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
                     FLAG_SCENE_AS_BACKGROUND &&
                 lastTriggerID < MONOCHROME_TRIGGER_ID &&
                 matchedTriggerId == lastTriggerID) {
        // New frame has the same Trigger ID, continuing an already running.
      } else if (sceneIsLastForegroundFrame &&
                 lastTriggerID < MONOCHROME_TRIGGER_ID &&
                 matchedTriggerId == lastTriggerID &&
                 ShouldSuppressFinishedSceneRetrigger(matchedTriggerId)) {
        // Keep the last visible scene frame instead of immediately
        // retriggering the same scene on the next matching normal frame.
        if (g_profileDynamicHotPaths) {
          ++g_profileSameFrameReturns;
        }
        MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
        return IDENTIFY_SAME_FRAME;
      } else if (scenePendingId >= 0 && frameID == scenePendingFrameId) {
        // The triggering frame again: the scene keeps waiting for the next
        // frame, and this one shows as usual.
      } else {
        if (sceneFrameCount > 0 &&
            (sceneOptionFlags & FLAG_SCENE_RESUME_IF_RETRIGGERED) ==
                FLAG_SCENE_RESUME_IF_RETRIGGERED &&
            lastTriggerID < 0xffffffff && sceneCurrentFrame < sceneFrameCount) {
          g_sceneResumeState[lastTriggerID] = {sceneCurrentFrame, now,
                                               sceneBackward};
        }

        // stop any scene
        if (sceneFrameCount > 0 || sceneEndHoldUntilMs > 0) {
          DebugLogSceneEvent(
              "stop-normal-frame", static_cast<uint16_t>(lastTriggerID),
              sceneCurrentFrame, sceneFrameCount, sceneDurationPerFrame,
              sceneOptionFlags, sceneInterruptable, sceneStartImmediately,
              sceneRepeatCount);
        }
        sceneFrameCount = 0;
        scenePendingId = -1;
        sceneIsLastForegroundFrame = false;
        sceneIsLastBackgroundFrame = false;
        sceneEndHoldUntilMs = 0;
        sceneEndHoldDurationMs = 0;
        sceneNextFrameAtMs = 0;
        mySerum.rotationtimer = 0;

        // lastfound is set by Identify_Frame, check if we have a new PUP
        // trigger, and a new scene trigger. While the display is monochrome
        // only a frame that turns it monochrome itself fires its triggers.
        const bool monochromeActive = monochromeMode || monochromePaletteMode;
        const bool monochromeFrame =
            IsCriticalMonochromeTriggerFrame(lastfound);
        const uint32_t pupTrigger = g_serumData.pupTriggerIDs[lastfound][0];
        const uint32_t sceneTrigger = g_serumData.triggerIDs[lastfound][0];
        if ((!monochromeActive ||
             (monochromeFrame && pupTrigger < 0xffffffff)) &&
            (pupTrigger != lastPupTriggerID ||
             lastPupTriggerTimestamp < (now - PUP_TRIGGER_REPEAT_TIMEOUT))) {
          lastPupTriggerID = mySerum.triggerID = pupTrigger;
          lastPupTriggerTimestamp = now;
        }
        if ((!monochromeActive ||
             (monochromeFrame && sceneTrigger < 0xffffffff)) &&
            (sceneTrigger != lastTriggerID ||
             lasttriggerTimestamp < (now - PUP_TRIGGER_REPEAT_TIMEOUT))) {
          lastTriggerID = sceneTrigger;
          lasttriggerTimestamp = now;
          if (DebugTraceAllInputsEnabled()) {
            Log("Serum debug trigger commit: inputCrc=%u frameId=%u "
                "triggerId=%u",
                g_debugCurrentInputCrc, lastfound, lastTriggerID);
          }

          if (DebugTraceAllInputsEnabled()) {
            Log("Serum debug trigger scene-gate: triggerId=%u "
                "sceneGeneratorActive=%s triggerValid=%s",
                lastTriggerID,
                (g_serumData.sceneGenerator &&
                 g_serumData.sceneGenerator->isActive())
                    ? "true"
                    : "false",
                lastTriggerID < 0xffffffff ? "true" : "false");
          }

          if (g_serumData.sceneGenerator->isActive() &&
              lastTriggerID < 0xffffffff) {
            const bool hasSceneInfo = g_serumData.sceneGenerator->getSceneInfo(
                lastTriggerID, sceneFrameCount, sceneDurationPerFrame,
                sceneInterruptable, sceneStartImmediately, sceneRepeatCount,
                sceneOptionFlags);
            if (DebugTraceAllInputsEnabled()) {
              Log("Serum debug trigger scene-info: triggerId=%u found=%s "
                  "frameCount=%u duration=%u interruptable=%s "
                  "startImmediately=%s repeat=%u options=%u",
                  lastTriggerID, hasSceneInfo ? "true" : "false",
                  sceneFrameCount, sceneDurationPerFrame,
                  sceneInterruptable ? "true" : "false",
                  sceneStartImmediately ? "true" : "false", sceneRepeatCount,
                  sceneOptionFlags);
            }
            const bool waitsForNextFrame =
                hasSceneInfo &&
                (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) == 0 &&
                g_serumData.sceneGenerator->getSceneStartMode(lastTriggerID) ==
                    SERUM_SCENE_START_WITH_NEXT_FRAME;
            if (waitsForNextFrame) {
              // This frame shows as usual; the next one starts the scene
              // (StartScene() then sets it up).
              DebugLogSceneEvent(
                  "wait-next-frame", static_cast<uint16_t>(lastTriggerID), 0,
                  sceneFrameCount, sceneDurationPerFrame, sceneOptionFlags,
                  sceneInterruptable, sceneStartImmediately, sceneRepeatCount);
              scenePendingId = static_cast<int32_t>(lastTriggerID);
              scenePendingFrameId = frameID;
              scenePendingInterruptable = sceneInterruptable;
              sceneFrameCount = 0;
            } else if (hasSceneInfo) {
              DebugLogSceneEvent(
                  "trigger", static_cast<uint16_t>(lastTriggerID), 0,
                  sceneFrameCount, sceneDurationPerFrame, sceneOptionFlags,
                  sceneInterruptable, sceneStartImmediately, sceneRepeatCount);
              const bool sceneIsBackground =
                  (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
                  FLAG_SCENE_AS_BACKGROUND;
              if (sceneIsBackground) {
                sceneStartImmediately = false;
              } else {
                // Foreground scenes and color rotations are mutually
                // exclusive.
                StopV2ColorRotations();
              }
              ConfigureSceneEndHold(lastTriggerID, sceneInterruptable,
                                    sceneOptionFlags);
              sceneFollowUpId =
                  g_serumData.sceneGenerator->nextSceneId(lastTriggerID);
              // Log(DMDUtil_LogLevel_DEBUG, "Serum: trigger ID %lu found in
              // scenes, frame count=%d, duration=%dms",
              //     m_pSerum->triggerID, sceneFrameCount,
              //     sceneDurationPerFrame);
              sceneCurrentFrame = 0;
              sceneBackward = false;
              if ((sceneOptionFlags & FLAG_SCENE_RESUME_IF_RETRIGGERED) ==
                  FLAG_SCENE_RESUME_IF_RETRIGGERED) {
                auto it = g_sceneResumeState.find(lastTriggerID);
                if (it != g_sceneResumeState.end()) {
                  if ((now - it->second.timestampMs) <=
                          SCENE_RESUME_WINDOW_MS &&
                      it->second.nextFrame < sceneFrameCount) {
                    sceneCurrentFrame = it->second.nextFrame;
                    sceneBackward = it->second.backward;
                  }
                  g_sceneResumeState.erase(it);
                }
              } else {
                g_sceneResumeState.erase(lastTriggerID);
              }
              if (sceneStartImmediately) {
                DebugLogSceneEvent("start-immediate",
                                   static_cast<uint16_t>(lastTriggerID), 0,
                                   sceneFrameCount, sceneDurationPerFrame,
                                   sceneOptionFlags, sceneInterruptable,
                                   sceneStartImmediately, sceneRepeatCount);
                // Rendering the scene's frame resets the reported trigger;
                // the frame's own PUP trigger is still news.
                const uint32_t reportedTrigger = mySerum.triggerID;
                uint32_t sceneRotationResult = Serum_RenderScene();
                mySerum.triggerID =
                    keepTriggersInternal ? 0xffffffff : reportedTrigger;
                if (sceneRotationResult & FLAG_RETURNED_V2_SCENE) {
                  MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
                  return sceneRotationResult;
                }
              } else if (sceneIsBackground) {
                DebugLogSceneEvent("prime-background",
                                   static_cast<uint16_t>(lastTriggerID), 0,
                                   sceneFrameCount, sceneDurationPerFrame,
                                   sceneOptionFlags, sceneInterruptable,
                                   sceneStartImmediately, sceneRepeatCount);
                const uint32_t reportedTrigger = mySerum.triggerID;
                uint32_t sceneRotationResult = Serum_RenderScene();
                mySerum.triggerID = reportedTrigger;
                if (sceneRotationResult & FLAG_RETURNED_V2_SCENE) {
                  backgroundScenePrimedThisCall = true;
                }
              }
              // A primed background scene waits as long as its first frame
              // shows (Serum_RenderScene() set that).
              if (!backgroundScenePrimedThisCall) {
                mySerum.rotationtimer = sceneDurationPerFrame;
              }
              rotationIsScene = true;
            }
          }
        }
      }
    }

    bool isBackgroundScene =
        (sceneFrameCount > 0 && (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
                                    FLAG_SCENE_AS_BACKGROUND);
    bool suppressPlaceholderBackground = isBackgroundScene &&
                                         !sceneFrameRequested &&
                                         !backgroundScenePrimedThisCall;
    bool isBackgroundSceneRequested =
        isBackgroundScene &&
        (sceneFrameRequested || backgroundScenePrimedThisCall);
    uint16_t nosprite[MAX_SPRITES_PER_FRAME];
    uint8_t nspr;
    uint16_t frx[MAX_SPRITES_PER_FRAME], fry[MAX_SPRITES_PER_FRAME],
        spx[MAX_SPRITES_PER_FRAME], spy[MAX_SPRITES_PER_FRAME],
        wid[MAX_SPRITES_PER_FRAME], hei[MAX_SPRITES_PER_FRAME];
    int16_t offx[MAX_SPRITES_PER_FRAME], offy[MAX_SPRITES_PER_FRAME];
    std::fill(nosprite, nosprite + MAX_SPRITES_PER_FRAME, SERUM_NO_SPRITE);

    // Sprite detection is timed for the profiler like the stages after it.
    const auto spriteCheckStart = g_profileDynamicHotPaths
                                      ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
    bool isspr =
        (sceneFrameRequested && !isBackgroundSceneRequested)
            ? false
            : Check_Spritesv2(
                  isBackgroundSceneRequested ? lastFrame : frame,
                  isBackgroundSceneRequested ? lastFrameId : lastfound,
                  nosprite, &nspr, frx, fry, spx, spy, wid, hei, offx, offy);
    if (g_profileDynamicHotPaths) {
      g_profileCheckSpritesV2Ns +=
          (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - spriteCheckStart)
              .count();
    }
    if (((frameID < MAX_NUMBER_FRAMES) || isspr) &&
        FrameHasRenderableContent(lastfound)) {
      const bool profileNow = g_profileDynamicHotPaths;
      std::chrono::steady_clock::time_point profStart;
      if (profileNow) {
        profStart = std::chrono::steady_clock::now();
      }
      if (!sceneIsLastBackgroundFrame && !backgroundScenePrimedThisCall) {
        Colorize_Framev2(frame, lastfound, false, false, false,
                         suppressPlaceholderBackground);
        DebugHashCurrentOutputFrame(lastfound, false);
      }
      if ((isBackgroundSceneRequested) || sceneIsLastBackgroundFrame) {
        const bool onlyDynamicForeground =
            (sceneOptionFlags & FLAG_SCENE_ONLY_DYNAMIC_CONTENT) ==
            FLAG_SCENE_ONLY_DYNAMIC_CONTENT;
        const bool replaceDynamicBlackForeground =
            (sceneOptionFlags & FLAG_SCENE_REPLACE_DYNAMIC_BLACK) ==
            FLAG_SCENE_REPLACE_DYNAMIC_BLACK;
        Colorize_Framev2(lastFrame, lastFrameId, true, onlyDynamicForeground,
                         replaceDynamicBlackForeground);
        DebugHashCurrentOutputFrame(lastFrameId, false);
      }
      if (profileNow) {
        g_profileColorizeFrameV2Ns +=
            (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - profStart)
                .count();
      }
      if (isspr) {
        std::chrono::steady_clock::time_point spriteStart;
        if (profileNow) {
          spriteStart = std::chrono::steady_clock::now();
        }
        uint8_t ti = 0;
        while (ti < nspr) {
          Colorize_Spritev2(
              isBackgroundSceneRequested ? lastFrame : frame, nosprite[ti],
              frx[ti], fry[ti], spx[ti], spy[ti], wid[ti], hei[ti],
              isBackgroundSceneRequested ? lastFrameId : lastfound, offx[ti],
              offy[ti]);
          ti++;
        }
        if (g_debugStageHashes &&
            DebugTraceMatches(g_debugCurrentInputCrc, isBackgroundSceneRequested
                                                          ? lastFrameId
                                                          : lastfound)) {
          uint64_t spriteHash = DebugHashBytesFNV1a64(
              ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.frame32)
                  ? static_cast<const void*>(mySerum.frame32)
                  : static_cast<const void*>(mySerum.frame64),
              ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.frame32)
                  ? static_cast<size_t>(mySerum.width32) * 32 * sizeof(uint16_t)
                  : static_cast<size_t>(mySerum.width64) * 64 *
                        sizeof(uint16_t));
          Log("Serum debug stage hash: frameId=%u inputCrc=%u "
              "stage=post-sprites "
              "hash=%llu sprites=%u",
              isBackgroundSceneRequested ? lastFrameId : lastfound,
              g_debugCurrentInputCrc,
              static_cast<unsigned long long>(spriteHash), nspr);
        }
        if (profileNow) {
          g_profileColorizeSpriteV2Ns +=
              (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - spriteStart)
                  .count();
        }
      }
      FinishProfileRenderedFrameOperationMaybe();

      bool allowParallelRotations =
          (sceneFrameCount == 0) ||
          ((sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
           FLAG_SCENE_AS_BACKGROUND);
      if (!sceneFrameRequested && allowParallelRotations) {
        uint16_t *pcr32, *pcr64;
        if (g_serumData.fheight == 32) {
          pcr32 = g_serumData.colorrotations_v2[lastfound];
          pcr64 = g_serumData.colorrotations_v2_extra[lastfound];
        } else {
          pcr32 = g_serumData.colorrotations_v2_extra[lastfound];
          pcr64 = g_serumData.colorrotations_v2[lastfound];
        }
        if (extraPlaneIsDerived) {
          // The upscaled plane carries rotation indices that were resolved
          // against the ORIGINAL plane's table, so it has to be driven by
          // that table. Without this the extra table is used instead -- and
          // for a colorization with no extra content that table reads as all
          // zeros, which makes every slot look inactive and the plane
          // silently stops rotating.
          pcr64 = pcr32;
        }

        bool isRotation = false;

        if (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) {
          memcpy(mySerum.rotations32, pcr32,
                 MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * 2);
          for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
            if (mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION] == 0 ||
                mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1] == 0) {
              colorrotnexttime32[ti] = 0;
              continue;
            }
            // Reset the timer if the previous frame had this rotation
            // inactive or if the last init time is more than a new rotation
            // away. Otherwise, we keep the already running timings for
            // subsequent frames like blinking PUSH START or GAME OVER.
            if (colorshiftinittime32[ti] +
                    mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1] <=
                now) {
              colorshiftinittime32[ti] = now;
              colorrotnexttime32[ti] =
                  colorshiftinittime32[ti] +
                  mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1];
            }

            if (colorrotnexttime32[ti] <= now)
              colorrotnexttime32[ti] =
                  colorshiftinittime32[ti] +
                  mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1];

            isRotation = true;
          }
        } else {
          ResetRotationPlane32();
        }
        if (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) {
          memcpy(mySerum.rotations64, pcr64,
                 MAX_COLOR_ROTATION_V2 * MAX_LENGTH_COLOR_ROTATION * 2);
          for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
            if (mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION] == 0 ||
                mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1] == 0) {
              colorrotnexttime64[ti] = 0;
              continue;
            }
            // Reset the timer if the previous frame had this rotation
            // inactive or if the last init time is more than a new rotation
            // away. Otherwise, we keep the already running timings for
            // subsequent frames like blinking PUSH START or GAME OVER.
            if (colorshiftinittime64[ti] +
                    mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1] <=
                now) {
              colorshiftinittime64[ti] = now;
              colorrotnexttime64[ti] =
                  colorshiftinittime64[ti] +
                  mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1];
            }

            if (colorrotnexttime64[ti] <= now)
              colorrotnexttime64[ti] =
                  colorshiftinittime64[ti] +
                  mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1];

            isRotation = true;
          }
        } else {
          ResetRotationPlane64();
        }

        uint32_t rotationTimer = isRotation ? Calc_Next_Rotationv2(now) : 0;
        if (rotationIsScene && mySerum.rotationtimer > 0) {
          if (rotationTimer == 0) {
            // Scene timer only.
          } else {
            mySerum.rotationtimer =
                std::min(mySerum.rotationtimer, rotationTimer);
          }
        } else {
          mySerum.rotationtimer = rotationTimer;
        }
      }

      if (0 == mySerum.rotationtimer && scenePendingId < 0 &&
          g_serumData.sceneGenerator->isActive() && !sceneFrameRequested &&
          sceneEndHoldUntilMs == 0 && sceneCurrentFrame >= sceneFrameCount &&
          g_serumData.sceneGenerator->getAutoStartSceneInfo(
              sceneFrameCount, sceneDurationPerFrame, sceneInterruptable,
              sceneStartImmediately, sceneRepeatCount, sceneOptionFlags)) {
        ConfigureSceneEndHold(g_serumData.sceneGenerator->getAutoStartSceneId(),
                              sceneInterruptable, sceneOptionFlags);
        sceneFollowUpId = g_serumData.sceneGenerator->nextSceneId(
            g_serumData.sceneGenerator->getAutoStartSceneId());
        mySerum.rotationtimer = g_serumData.sceneGenerator->getAutoStartTimer();
        rotationIsScene = true;
      }

      if (keepTriggersInternal ||
          mySerum.triggerID >= PUP_TRIGGER_MAX_THRESHOLD)
        mySerum.triggerID = 0xffffffff;

      // The frame is finished. If it came out as the picture already on
      // display, say so instead of announcing a new one: the caller then keeps
      // what it has, sends nothing to the display, and anything keyed on a
      // frame arriving -- a rotation part way through its cycle, most of all --
      // carries on rather than starting over.
      //
      // Only where reporting it cannot mean anything else. A scene has to keep
      // being driven whatever it currently looks like, a trigger fired by this
      // frame is news in itself, and a frame that paints identically but
      // rotates differently has to be announced or its colours would never
      // start moving.
      const uint32_t outputCrc = CurrentOutputCrc();
      const uint32_t rotationCrc = CurrentRotationCrc();
      const bool mayReportSameOutput =
          !sceneFrameRequested && !rotationIsScene && sceneFrameCount == 0 &&
          sceneEndHoldUntilMs == 0 && mySerum.triggerID == 0xffffffff;
      if (FinishedFrameIsAlreadyOnDisplay(mayReportSameOutput, outputCrc,
                                          rotationCrc)) {
        ++sameOutputReportCount;
        if (DebugTraceAllInputsEnabled()) {
          Log("Serum debug input result: api=v2 inputCrc=%u "
              "result=same-output frameId=%u",
              g_debugCurrentInputCrc, lastfound);
        }
        // The same answer the identifier gives when the ROM frame itself has
        // not changed, so a caller needs to understand nothing new.
        mySerum.frameID = IDENTIFY_NO_FRAME;
        if (g_profileDynamicHotPaths) ++g_profileSameFrameReturns;
        MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
        return IDENTIFY_SAME_FRAME;
      }
      lastReportedOutputCrc = outputCrc;
      lastReportedRotationCrc = rotationCrc;
      lastReportedOutputValid = true;

      MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
      return (uint32_t)mySerum.rotationtimer |
             (rotationIsScene ? FLAG_RETURNED_V2_SCENE : 0);
    }
  } else if (firstUnknownFrameTimestamp == 0) {
    firstUnknownFrameTimestamp = now;
  }

  if (DebugTraceAllInputsEnabled()) {
    Log("Serum debug input result: api=v2 inputCrc=%u result=no-frame "
        "sceneRequested=%s",
        g_debugCurrentInputCrc, sceneFrameRequested ? "true" : "false");
  }

  mySerum.triggerID = 0xffffffff;

  // Whatever this path puts on the display, it is not the frame the record
  // describes.
  ReportedOutputNoLongerOnDisplay();

  if (monochromeMode || monochromePaletteMode ||
      (ignoreUnknownFramesTimeout && firstUnknownFrameTimestamp > 0 &&
       (now - firstUnknownFrameTimestamp) >= ignoreUnknownFramesTimeout) ||
      (maxFramesToSkip && (frameID == IDENTIFY_NO_FRAME) &&
       (++framesSkippedCounter >= maxFramesToSkip))) {
    // Apply monochrome to original resolution. An is256x64 project has no
    // such plane (frame32 is never allocated for it), so it takes the last
    // branch and gets its one plane, the 256x64 one, from the block below.
    uint16_t* monochromeFrame = nullptr;
    if (g_serumData.fheight == 32 && mySerum.frame32) {
      monochromeFrame = mySerum.frame32;
      mySerum.flags = FLAG_RETURNED_32P_FRAME_OK;
      mySerum.width32 = g_serumData.fwidth;
      mySerum.width64 = 0;
    } else if (g_serumData.fheight == 64 && mySerum.frame64) {
      monochromeFrame = mySerum.frame64;
      mySerum.flags = FLAG_RETURNED_64P_FRAME_OK;
      mySerum.width64 = g_serumData.fwidth;
      mySerum.width32 = 0;
    } else {
      mySerum.flags = 0;
      mySerum.width32 = 0;
      mySerum.width64 = 0;
    }
    if (monochromeFrame) {
      for (uint16_t y = 0; y < g_serumData.fheight; y++) {
        for (uint16_t x = 0; x < g_serumData.fwidth; x++) {
          uint8_t src = frame[y * g_serumData.fwidth + x];
          if (monochromePaletteV2Length > 0 &&
              src < monochromePaletteV2Length) {
            monochromeFrame[y * g_serumData.fwidth + x] =
                monochromePaletteV2[src];
          } else if (g_serumData.nocolors < 16) {
            monochromeFrame[y * g_serumData.fwidth + x] = grayscale_4[src];
          } else {
            monochromeFrame[y * g_serumData.fwidth + x] = grayscale_16[src];
          }
        }
      }
    }
    // Apply monochrome to extra resolution (HD) if available
    uint16_t* monochromeFrameExtra = nullptr;
    if (g_serumData.fheight_extra > 0) {
      if (g_serumData.fheight_extra == 32 && mySerum.frame32) {
        monochromeFrameExtra = mySerum.frame32;
        mySerum.flags |= FLAG_RETURNED_32P_FRAME_OK;
        mySerum.width32 = g_serumData.fwidth_extra;
      } else if (g_serumData.fheight_extra == 64 && mySerum.frame64) {
        monochromeFrameExtra = mySerum.frame64;
        mySerum.flags |= FLAG_RETURNED_64P_FRAME_OK;
        mySerum.width64 = g_serumData.fwidth_extra;
      }
    }
    if (monochromeFrameExtra && g_serumData.fwidth_extra > 0 &&
        g_serumData.fheight_extra > 0) {
      extraPlaneIsDerived = false;
      // The plane now holds the monochrome picture. lastUpscaledSdCrc still
      // describes the colorized frame it was last derived from, and the
      // frame that ends the monochrome stretch is very often that same
      // picture again -- so without this the plane would be kept, and the
      // colorized 32p frame would stand beside a grey 64p one until the
      // picture changed.
      if (monochromeFrameExtra == mySerum.frame64) ExtraPlaneNoLongerDerived();
      // Scale from original frame to extra resolution
      const bool upscaleExtra = IsExactDoubleExtraPlane();
      const bool extraIsNative = ExtraPlaneIsNative();
      for (uint16_t y = 0; y < g_serumData.fheight_extra; y++) {
        for (uint16_t x = 0; x < g_serumData.fwidth_extra; x++) {
          uint8_t src;
          if (extraIsNative) {
            // The ROM frame has this plane's geometry: nothing to scale.
            src = frame[(uint32_t)y * g_serumData.fwidth_extra + x];
          } else if (upscaleExtra) {
            src = SampleUpscaled2x(frame, g_serumData.fwidth,
                                   g_serumData.fheight, x, y);
          } else {
            const uint16_t srcX =
                (x * g_serumData.fwidth) / g_serumData.fwidth_extra;
            const uint16_t srcY =
                (y * g_serumData.fheight) / g_serumData.fheight_extra;
            src = frame[srcY * g_serumData.fwidth + srcX];
          }
          if (monochromePaletteV2Length > 0 &&
              src < monochromePaletteV2Length) {
            monochromeFrameExtra[y * g_serumData.fwidth_extra + x] =
                monochromePaletteV2[src];
          } else if (g_serumData.nocolors < 16) {
            monochromeFrameExtra[y * g_serumData.fwidth_extra + x] =
                grayscale_4[src];
          } else {
            monochromeFrameExtra[y * g_serumData.fwidth_extra + x] =
                grayscale_16[src];
          }
        }
      }
    }
    if (upscaleExtraFromOriginal &&
        !(mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) &&
        (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK)) {
      // No authored extra plane to render monochrome into, but the caller
      // asked for 64p output. Derive it from the monochrome original plane so
      // the output resolution stays stable across colorized and uncolorized
      // frames. Monochrome output never rotates, so the rotation plane is
      // neutralized rather than carried.
      UpscaleOriginalPlaneIntoExtra(false);
      // Derived from the monochrome picture, not from a colorized frame32.
      ExtraPlaneNoLongerDerived();
    }
    mySerum.frameID = 0xfffffffd;  // monochrome frame ID
    if (DebugTraceAllInputsEnabled()) {
      Log("Serum debug input result: api=v2 inputCrc=%u result=monochrome",
          g_debugCurrentInputCrc);
    }

    // disable render features like rotations
    for (uint8_t ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
      colorrotnexttime32[ti] = 0;
      colorrotnexttime64[ti] = 0;
    }
    mySerum.rotationtimer = 0;
    FinishProfileRenderedFrameOperationMaybe();

    return 0;  // "colorized" frame with no rotations
  }

  if (g_profileDynamicHotPaths && !sceneFrameRequested) {
    ++g_profileNoFrameReturns;
  }
  return IDENTIFY_NO_FRAME;  // no new frame, client has to update rotations!
}

// ---- Signed colorizations (SerumSigning.h)
//
// What the signature of the loaded cROMc says. A colorization changed after
// its author signed it is still loaded and colorized, but libserum shows a
// notice for kNoticeAtStartMs from the first frame on, and for
// kNoticeReminderMs every kNoticeReminderMinGapMs to kNoticeReminderMaxGapMs
// after: the colorization's notice frame (SerumData::noticeFrameId), in place
// of the frames it identifies, or, for a colorization without one or whose
// notice frame is gone, the words "COLORIZATION MODIFIED" over every frame.

static constexpr uint32_t kNoticeAtStartMs = 10000;
static constexpr uint32_t kNoticeReminderMs = 5000;
static constexpr uint32_t kNoticeReminderMinGapMs = 5 * 60 * 1000;
static constexpr uint32_t kNoticeReminderMaxGapMs = 10 * 60 * 1000;

// What showing the notice frame changes and its end gives back: the frames
// that came while it showed are not seen.
struct NoticeSavedIdentification {
  uint32_t lastfound = 0;
  uint32_t lastfoundNormal = 0;
  bool firstMatchNormal = true;
  uint32_t lastFrameId = 0;
  uint32_t lastTriggerId = 0xffffffff;
  uint32_t lastTriggerTimestamp = 0;
  uint32_t lastPupTriggerId = 0xffffffff;
  uint32_t lastPupTriggerTimestamp = 0;
  bool monochromeMode = false;
  bool monochromePaletteMode = false;
  std::vector<uint8_t> lastFrame;
};

struct NoticeState {
  // The first frame came: the notice at the start was shown or is showing.
  bool started = false;
  bool showing = false;
  // The notice frame was rendered for this showing.
  bool rendered = false;
  uint32_t untilMs = 0;
  uint32_t nextAtMs = 0;
  // The colorize calls nested in one from the host (scenes render through
  // them); only the outermost one is a ROM frame of the host.
  int colorizeDepth = 0;
  NoticeSavedIdentification saved;
  std::minstd_rand random{std::random_device{}()};
};
static NoticeState g_notice;

static void ResetNotice(void) {
  const int depth = g_notice.colorizeDepth;
  g_notice = NoticeState{};
  g_notice.colorizeDepth = depth;
  g_authenticity = serum_signing::CheckResult{};
}

static bool NoticeWanted(void) {
  return cromloaded && enabled &&
         g_authenticity.authenticity == serum_signing::Authenticity::Modified;
}

static bool HasNoticeFrame(void) {
  return g_serumData.noticeFrameId < g_serumData.nframes &&
         g_serumData.noticeOriginal.size() == NativeFramePixels();
}

static bool NoticeTimeReached(uint32_t now, uint32_t at) {
  return (int32_t)(now - at) >= 0;
}

// Ends a running scene, as a frame that starts none does.
static void StopSceneForNotice(void) {
  sceneFrameCount = 0;
  sceneCurrentFrame = 0;
  sceneIsLastForegroundFrame = false;
  sceneIsLastBackgroundFrame = false;
  sceneEndHoldUntilMs = 0;
  sceneEndHoldDurationMs = 0;
  sceneNextFrameAtMs = 0;
  mySerum.rotationtimer = 0;
}

static void BeginNotice(uint32_t now, uint32_t durationMs) {
  g_notice.showing = true;
  g_notice.rendered = false;
  g_notice.untilMs = now + durationMs;
  if (HasNoticeFrame()) {
    NoticeSavedIdentification& saved = g_notice.saved;
    saved.lastfound = lastfound;
    saved.lastfoundNormal = lastfound_normal;
    saved.firstMatchNormal = first_match_normal;
    saved.lastFrameId = lastFrameId;
    saved.lastTriggerId = lastTriggerID;
    saved.lastTriggerTimestamp = lasttriggerTimestamp;
    saved.lastPupTriggerId = lastPupTriggerID;
    saved.lastPupTriggerTimestamp = lastPupTriggerTimestamp;
    saved.monochromeMode = monochromeMode;
    saved.monochromePaletteMode = monochromePaletteMode;
    saved.lastFrame.assign(lastFrame, lastFrame + NativeFramePixels());
  }
  // The frame on display shows the notice only once it is rendered again.
  ForceNormalFrameRefreshAfterSceneEnd();
  ReportedOutputNoLongerOnDisplay();
}

static void EndNotice(uint32_t now) {
  g_notice.showing = false;
  const uint32_t gap =
      kNoticeReminderMinGapMs +
      (uint32_t)(g_notice.random() %
                 (kNoticeReminderMaxGapMs - kNoticeReminderMinGapMs + 1));
  g_notice.nextAtMs = now + gap;
  if (g_notice.rendered) {
    StopSceneForNotice();
    StopV2ColorRotations();
    const NoticeSavedIdentification& saved = g_notice.saved;
    lastfound = saved.lastfound;
    lastfound_normal = saved.lastfoundNormal;
    first_match_normal = saved.firstMatchNormal;
    lastFrameId = saved.lastFrameId;
    lastTriggerID = saved.lastTriggerId;
    lasttriggerTimestamp = saved.lastTriggerTimestamp;
    lastPupTriggerID = saved.lastPupTriggerId;
    lastPupTriggerTimestamp = saved.lastPupTriggerTimestamp;
    monochromeMode = saved.monochromeMode;
    monochromePaletteMode = saved.monochromePaletteMode;
    if (saved.lastFrame.size() == NativeFramePixels())
      memcpy(lastFrame, saved.lastFrame.data(), saved.lastFrame.size());
  }
  g_notice.rendered = false;
  // The ROM frame that comes next is shown, even if it is the one shown
  // before the notice.
  ForceNormalFrameRefreshAfterSceneEnd();
  ReportedOutputNoLongerOnDisplay();
}

static uint32_t Serum_ColorizeWithMetadatav2Internal(uint8_t* frame,
                                                     bool sceneFrameRequested,
                                                     uint32_t knownFrameId);

// The notice frame, colorized as if its ROM frame had come: with its
// background, sprites, dynamic content, color rotations and the scene its
// trigger starts. It reports no PUP trigger.
static uint32_t RenderNoticeFrame(void) {
  StopSceneForNotice();
  const uint32_t result = Serum_ColorizeWithMetadatav2Internal(
      g_serumData.noticeOriginal.data(), false, g_serumData.noticeFrameId);
  mySerum.triggerID = 0xffffffff;
  return result;
}

// Starts, keeps or ends the notice for a ROM frame of the host. True when the
// notice frame answers the call (result).
static bool NoticeTakesFrame(uint32_t& result) {
  if (!NoticeWanted()) return false;
  const uint32_t now = GetMonotonicTimeMs();
  if (!g_notice.started) {
    g_notice.started = true;
    BeginNotice(now, kNoticeAtStartMs);
  } else if (!g_notice.showing && NoticeTimeReached(now, g_notice.nextAtMs)) {
    BeginNotice(now, kNoticeReminderMs);
  } else if (g_notice.showing && NoticeTimeReached(now, g_notice.untilMs)) {
    EndNotice(now);
  }
  if (!g_notice.showing || !HasNoticeFrame()) return false;
  if (g_notice.rendered) {
    result = IDENTIFY_SAME_FRAME;
    return true;
  }
  g_notice.rendered = true;
  result = RenderNoticeFrame();
  return true;
}

// 5x7 capitals, a row per byte, bit 4 the leftmost pixel.
static const uint8_t kNoticeFont[26][7] = {
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // A
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},  // B
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},  // C
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},  // D
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},  // E
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},  // F
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},  // G
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // H
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},  // I
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},  // J
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},  // K
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},  // L
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},  // M
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},  // N
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // O
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},  // P
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},  // Q
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},  // R
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},  // S
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},  // T
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // U
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},  // V
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},  // W
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},  // X
    {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04},  // Y
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},  // Z
};
static constexpr char kNoticeText[] = "COLORIZATION MODIFIED";
static constexpr uint16_t kNoticeTextColor = 0xffff;

// The words over one plane: white capitals on a black band across the middle,
// twice as large on a plane that has room for it. Their pixels take part in
// no color rotation.
static void DrawNoticeText(uint16_t* plane, uint16_t* rotationsInFrame,
                           uint32_t width, uint32_t height) {
  if (!plane || width == 0 || height == 0) return;
  const uint32_t textWidth = (uint32_t)(sizeof(kNoticeText) - 1) * 6 - 1;
  uint32_t scale = height / 32;
  while (scale > 1 && textWidth * scale > width) --scale;
  if (scale == 0) scale = 1;
  const uint32_t bandHeight = 9 * scale;
  if (bandHeight > height) return;
  const uint32_t bandTop = (height - bandHeight) / 2;
  const int32_t left = ((int32_t)width - (int32_t)(textWidth * scale)) / 2;
  for (uint32_t y = bandTop; y < bandTop + bandHeight; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t i = y * width + x;
      uint16_t color = 0;
      const int32_t tx = ((int32_t)x - left) / (int32_t)scale;
      const int32_t ty = (int32_t)((y - bandTop) / scale) - 1;
      if ((int32_t)x >= left && tx < (int32_t)textWidth && ty >= 0 && ty < 7) {
        const char c = kNoticeText[tx / 6];
        const int32_t column = tx % 6;
        if (c >= 'A' && c <= 'Z' && column < 5 &&
            (kNoticeFont[c - 'A'][ty] >> (4 - column)) & 1)
          color = kNoticeTextColor;
      }
      plane[i] = color;
      if (rotationsInFrame) {
        rotationsInFrame[i * 2] = 0xffff;
        rotationsInFrame[i * 2 + 1] = 0xffff;
      }
    }
  }
}

// The words over every plane of the output, while the notice shows for a
// colorization without a notice frame.
static void DrawNoticeTextIfShowing(void) {
  if (!NoticeWanted() || !g_notice.showing || HasNoticeFrame()) return;
  if ((mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) && mySerum.width32)
    DrawNoticeText(mySerum.frame32, mySerum.rotationsinframe32, mySerum.width32,
                   32);
  if ((mySerum.flags & FLAG_RETURNED_64P_FRAME_OK) && mySerum.width64)
    DrawNoticeText(mySerum.frame64, mySerum.rotationsinframe64, mySerum.width64,
                   64);
}

// Logs the colorization's text (author, license, terms), line by line.
static void LogColorizationText(void) {
  const std::string& text = g_serumData.colorizationText;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    if (end > start) Log("%s", text.substr(start, end - start).c_str());
    start = end + 1;
  }
}

SERUM_API const char* Serum_GetColorizationText(void) {
  SERUM_API_GUARD_START("Serum_GetColorizationText")
  return g_serumData.colorizationText.c_str();
  SERUM_API_GUARD_END("Serum_GetColorizationText", "")
}

SERUM_API const char* Serum_GetRomName(void) {
  SERUM_API_GUARD_START("Serum_GetRomName")
  return g_serumData.rname;
  SERUM_API_GUARD_END("Serum_GetRomName", "")
}

// Logs what the signature of a loaded cROMc says.
static void LogAuthenticity(void) {
  switch (g_authenticity.authenticity) {
    case serum_signing::Authenticity::Unsigned:
      Log("The colorization is not signed: its author cannot be confirmed");
      break;
    case serum_signing::Authenticity::Signed:
      Log("The colorization is signed by %s (%s)", g_authenticity.name.c_str(),
          g_authenticity.identity.c_str());
      break;
    case serum_signing::Authenticity::Modified:
      if (g_authenticity.name.empty()) {
        Log("The colorization was modified: %s", g_authenticity.reason.c_str());
      } else {
        Log("The colorization was modified: %s (the signature names %s, "
            "%s)",
            g_authenticity.reason.c_str(), g_authenticity.name.c_str(),
            g_authenticity.identity.c_str());
      }
      break;
  }
}

static void CopyAuthenticity(const serum_signing::CheckResult& result,
                             Serum_Authenticity* out) {
  const uint32_t size = out->size;
  memset(out, 0, sizeof(*out));
  out->size = size;
  switch (result.authenticity) {
    case serum_signing::Authenticity::Unsigned:
      out->status = SERUM_AUTHENTICITY_UNSIGNED;
      break;
    case serum_signing::Authenticity::Signed:
      out->status = SERUM_AUTHENTICITY_SIGNED;
      break;
    case serum_signing::Authenticity::Modified:
      out->status = SERUM_AUTHENTICITY_MODIFIED;
      break;
  }
  strcpy_s(out->identity, sizeof(out->identity), result.identity.c_str());
  strcpy_s(out->name, sizeof(out->name), result.name.c_str());
  strcpy_s(out->reason, sizeof(out->reason), result.reason.c_str());
}

SERUM_API bool Serum_GetAuthenticity(Serum_Authenticity* authenticity) {
  SERUM_API_GUARD_START("Serum_GetAuthenticity")
  if (!authenticity || authenticity->size < sizeof(Serum_Authenticity))
    return false;
  CopyAuthenticity(g_authenticity, authenticity);
  return true;
  SERUM_API_GUARD_END("Serum_GetAuthenticity", false)
}

SERUM_API bool Serum_CheckConcentrateSignature(
    const char* const cromcPath, Serum_Authenticity* authenticity) {
  SERUM_API_GUARD_START("Serum_CheckConcentrateSignature")
  if (!cromcPath || !authenticity ||
      authenticity->size < sizeof(Serum_Authenticity))
    return false;
  CopyAuthenticity(serum_signing::CheckFile(cromcPath), authenticity);
  return true;
  SERUM_API_GUARD_END("Serum_CheckConcentrateSignature", false)
}

SERUM_API bool Serum_Signing_PublicKey(const uint8_t seed[32],
                                       uint8_t publicKey[32]) {
  SERUM_API_GUARD_START("Serum_Signing_PublicKey")
  if (!seed || !publicKey) return false;
  serum_signing::Seed s;
  memcpy(s.data(), seed, s.size());
  const serum_signing::PublicKey key = serum_signing::PublicKeyFromSeed(s);
  memcpy(publicKey, key.data(), key.size());
  return true;
  SERUM_API_GUARD_END("Serum_Signing_PublicKey", false)
}

SERUM_API bool Serum_Signing_CheckCertificate(
    const char* const certificate, const uint8_t publicKey[32],
    Serum_Authenticity* authenticity) {
  SERUM_API_GUARD_START("Serum_Signing_CheckCertificate")
  if (!certificate || !authenticity ||
      authenticity->size < sizeof(Serum_Authenticity))
    return false;
  serum_signing::CheckResult result;
  result.authenticity = serum_signing::Authenticity::Modified;
  std::vector<uint8_t> bytes;
  std::vector<serum_signing::Certificate> chain;
  if (!serum_signing::ChainFromText(certificate, bytes) ||
      !serum_signing::ParseChain(bytes.data(), bytes.size(), chain)) {
    result.reason = "no certificate";
  } else {
    result.identity = chain.front().identity;
    result.name = chain.front().name;
    if (!serum_signing::CheckChain(chain, result.reason)) {
      // reason says why
    } else if (publicKey &&
               memcmp(chain.front().key.data(), publicKey, 32) != 0) {
      result.reason = "the certificate is for another key";
    } else {
      result.authenticity = serum_signing::Authenticity::Signed;
    }
  }
  CopyAuthenticity(result, authenticity);
  return result.authenticity == serum_signing::Authenticity::Signed;
  SERUM_API_GUARD_END("Serum_Signing_CheckCertificate", false)
}

// Appends the signature block to the cROMc just written.
static bool SignConcentrate(const char* const cromcPath,
                            const Serum_Signing_Key& key) {
  std::vector<uint8_t> chain;
  std::vector<serum_signing::Certificate> certificates;
  if (!key.seed || !key.certificate ||
      !serum_signing::ChainFromText(key.certificate, chain) ||
      !serum_signing::ParseChain(chain.data(), chain.size(), certificates)) {
    SetLastErrorMessage("Serum_ConcentrateFromSourceSigned: no certificate");
    return false;
  }
  serum_signing::Seed seed;
  memcpy(seed.data(), key.seed, seed.size());
  if (certificates.front().key != serum_signing::PublicKeyFromSeed(seed)) {
    SetLastErrorMessage(
        "Serum_ConcentrateFromSourceSigned: the certificate is for another "
        "key");
    return false;
  }
  std::vector<uint8_t> content;
  {
    std::ifstream in(cromcPath, std::ios::binary);
    content.assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
    if (!in && !in.eof()) return false;
  }
  const std::vector<uint8_t> trailer = serum_signing::BuildTrailer(
      serum_signing::ContentDigestOf(content.data(), content.size()), chain,
      seed);
  std::ofstream out(cromcPath, std::ios::binary | std::ios::app);
  out.write(reinterpret_cast<const char*>(trailer.data()),
            (std::streamsize)trailer.size());
  out.close();
  if (!out) {
    SetLastErrorMessage(
        "Serum_ConcentrateFromSourceSigned: the signature was not written");
    return false;
  }
  return true;
}

SERUM_API uint32_t
Serum_ColorizeWithMetadatav2(uint8_t* frame, bool sceneFrameRequested = false) {
  SERUM_API_GUARD_START("Serum_ColorizeWithMetadatav2")
  BeginProfileFrameOperation();
  uint32_t result = IDENTIFY_NO_FRAME;
  const bool fromHost = g_notice.colorizeDepth == 0 && !sceneFrameRequested;
  ++g_notice.colorizeDepth;
  try {
    if (!fromHost || !NoticeTakesFrame(result)) {
      result = Serum_ColorizeWithMetadatav2Internal(frame, sceneFrameRequested,
                                                    IDENTIFY_NO_FRAME);
      if (fromHost) DrawNoticeTextIfShowing();
    }
  } catch (...) {
    --g_notice.colorizeDepth;
    throw;
  }
  --g_notice.colorizeDepth;
  EndProfileFrameOperation();
  MaybeLogDynamicHotPathProfileWindow(sceneFrameRequested);
  return result;
  SERUM_API_GUARD_END("Serum_ColorizeWithMetadatav2", IDENTIFY_NO_FRAME)
}

SERUM_API uint32_t Serum_Colorize(uint8_t* frame) {
  SERUM_API_GUARD_START("Serum_Colorize")
  // return IDENTIFY_NO_FRAME if no new frame detected
  // return 0 if new frame with no rotation detected
  // return > 0 if new frame with rotations detected, the value is the delay
  // before the first rotation in ms
  if (g_serumData.SerumVersion == SERUM_V2)
    return Serum_ColorizeWithMetadatav2(frame);
  return IDENTIFY_NO_FRAME;
  SERUM_API_GUARD_END("Serum_Colorize", IDENTIFY_NO_FRAME)
}

// One more run of the running scene: a repeat count of 1 loops, a higher one
// counts down; false when no run follows.
static bool NextSceneRun(void) {
  if (sceneRepeatCount == 0) return false;
  if (sceneRepeatCount > 1 && --sceneRepeatCount <= 1) {
    sceneRepeatCount = 0;  // no more repeat
  }
  return true;
}

// The step after the one just shown; sceneCurrentFrame >= sceneFrameCount when
// the scene has finished. Played back and forth (FLAG_SCENE_BACK_AND_FORTH), a
// run goes from the first frame to the last and back to the second; the next
// run starts at the first, and the last run ends on it.
static void AdvanceSceneFrame(void) {
  if ((sceneOptionFlags & FLAG_SCENE_BACK_AND_FORTH) == 0 ||
      sceneFrameCount < 2) {
    sceneCurrentFrame++;
    if (sceneCurrentFrame >= sceneFrameCount && NextSceneRun()) {
      sceneCurrentFrame = 0;
    }
    return;
  }
  if (!sceneBackward) {
    if (sceneCurrentFrame + 1 < sceneFrameCount) {
      sceneCurrentFrame++;
      return;
    }
    sceneBackward = true;
  }
  if (sceneCurrentFrame > 1) {
    sceneCurrentFrame--;
  } else if (sceneCurrentFrame == 1) {
    sceneCurrentFrame = 0;
    if (NextSceneRun()) sceneBackward = false;
  } else {
    sceneCurrentFrame = sceneFrameCount;  // the last run is over
  }
}

uint32_t Serum_RenderScene(void) {
  BeginProfileFrameOperation();
  auto finishSceneProfile = [&](uint32_t result) -> uint32_t {
    EndProfileFrameOperation();
    return result;
  };
  if (g_serumData.sceneGenerator->isActive() &&
      (sceneCurrentFrame < sceneFrameCount || sceneEndHoldUntilMs > 0)) {
    const uint32_t now = GetMonotonicTimeMs();
    if (sceneEndHoldUntilMs > 0) {
      if (now < sceneEndHoldUntilMs) {
        DebugLogSceneEvent(
            "end-hold", static_cast<uint16_t>(lastTriggerID), sceneCurrentFrame,
            sceneFrameCount, sceneDurationPerFrame, sceneOptionFlags,
            sceneInterruptable, sceneStartImmediately, sceneRepeatCount);
        mySerum.rotationtimer = sceneEndHoldUntilMs - now;
        return finishSceneProfile((mySerum.rotationtimer & 0xffff) |
                                  FLAG_RETURNED_V2_SCENE);
      }

      // End hold elapsed: finish scene now.
      sceneEndHoldUntilMs = 0;
      sceneNextFrameAtMs = 0;
      DebugLogSceneEvent(
          "end-hold-finished", static_cast<uint16_t>(lastTriggerID),
          sceneCurrentFrame, sceneFrameCount, sceneDurationPerFrame,
          sceneOptionFlags, sceneInterruptable, sceneStartImmediately,
          sceneRepeatCount);
      // A scene that follows starts in place of the finish mode and shows its
      // first frame now, below.
      if (!StartFollowUpScene(now)) {
        sceneFrameCount = 0;
        mySerum.rotationtimer = 0;
        ForceNormalFrameRefreshAfterSceneEnd();
        const uint8_t sceneFinishMode =
            sceneOptionFlags & FLAG_SCENE_FINISH_MODE_MASK;

        switch (sceneFinishMode) {
          case FLAG_SCENE_BLACK_WHEN_FINISHED:
            sceneIsLastForegroundFrame = false;
            sceneIsLastBackgroundFrame = false;
            if (mySerum.frame32)
              memset(mySerum.frame32, 0, 32 * OriginalPlaneWidth());
            if (mySerum.frame64) {
              memset(mySerum.frame64, 0, 64 * mySerum.width64);
              ExtraPlaneNoLongerDerived();
            }
            ReportedOutputNoLongerOnDisplay();
            FinishProfileRenderedFrameOperationMaybe();
            break;

          case FLAG_SCENE_SHOW_PREVIOUS_FRAME_WHEN_FINISHED:
            sceneIsLastForegroundFrame = false;
            sceneIsLastBackgroundFrame = false;
            if (lastfound < MAX_NUMBER_FRAMES &&
                FrameHasRenderableContent(lastfound)) {
              Serum_ColorizeWithMetadatav2(lastFrame);
            } else {
              if (mySerum.frame32)
                memset(mySerum.frame32, 0, 32 * OriginalPlaneWidth());
              if (mySerum.frame64) {
                memset(mySerum.frame64, 0, 64 * mySerum.width64);
                ExtraPlaneNoLongerDerived();
              }
              ReportedOutputNoLongerOnDisplay();
              FinishProfileRenderedFrameOperationMaybe();
            }
            break;

          case 0:  // keep the last frame of the scene
          default:
            if (sceneEndHoldDurationMs > 0 && !sceneInterruptable) {
              // autoStart+flag0 for non-interruptable scene means timed
              // end-hold.
              break;
            }
            if (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) {
              sceneIsLastBackgroundFrame = true;
              sceneIsLastForegroundFrame = false;
            } else {
              sceneIsLastForegroundFrame = true;
              sceneIsLastBackgroundFrame = false;
            }
            break;
        }

        return finishSceneProfile(FLAG_RETURNED_V2_SCENE);
      }
    }

    bool renderedFromDirectTriplet = false;
    uint8_t currentGroup = 1;
    // On its way back a scene ends on its first frame in the group it ran in.
    bool hasGroup = g_serumData.sceneGenerator->updateAndGetCurrentGroup(
        static_cast<uint16_t>(lastTriggerID), sceneCurrentFrame,
        sceneBackward ? sceneGroup : -1, currentGroup);
    sceneGroup = currentGroup;
    // How long this step's frame shows: its own duration, else the scene's.
    const uint16_t shownFrameMs = g_serumData.sceneGenerator->frameDurationMs(
        static_cast<uint16_t>(lastTriggerID), currentGroup, sceneCurrentFrame,
        sceneDurationPerFrame);
    if (hasGroup && !g_serumData.sceneFrameIdByTriplet.empty()) {
      auto it = g_serumData.sceneFrameIdByTriplet.find(
          MakeSceneTripletKey(g_serumData.sceneGenerator->framesSceneId(
                                  static_cast<uint16_t>(lastTriggerID)),
                              currentGroup, sceneCurrentFrame));
      if (it != g_serumData.sceneFrameIdByTriplet.end() &&
          it->second < g_serumData.nframes) {
        if (sceneNextFrameAtMs > now) {
          const uint16_t waitMs =
              static_cast<uint16_t>(sceneNextFrameAtMs - now);
          DebugLogSceneEvent(
              "triplet-wait", static_cast<uint16_t>(lastTriggerID),
              sceneCurrentFrame, sceneFrameCount, sceneDurationPerFrame,
              sceneOptionFlags, sceneInterruptable, sceneStartImmediately,
              sceneRepeatCount, currentGroup, waitMs);
          mySerum.rotationtimer = waitMs;
          return finishSceneProfile(mySerum.rotationtimer |
                                    FLAG_RETURNED_V2_SCENE);
        }
        mySerum.rotationtimer = shownFrameMs;
        sceneNextFrameAtMs = now + shownFrameMs;
        Serum_ColorizeWithMetadatav2Internal(sceneFrame, true, it->second);
        renderedFromDirectTriplet = true;
      }
    }
    if (DebugSceneVerboseEnabled()) {
      Log("Serum debug scene path: sceneId=%u frameIndex=%u group=%u "
          "usedTriplet=%s tripletCount=%u",
          static_cast<uint16_t>(lastTriggerID), sceneCurrentFrame, currentGroup,
          renderedFromDirectTriplet ? "true" : "false",
          static_cast<uint32_t>(g_serumData.sceneFrameIdByTriplet.size()));
    }
    if (!renderedFromDirectTriplet) {
      uint16_t result = g_serumData.sceneGenerator->generateFrame(
          g_serumData.sceneGenerator->framesSceneId(
              static_cast<uint16_t>(lastTriggerID)),
          sceneCurrentFrame, sceneFrame, hasGroup ? currentGroup : -1);
      DebugLogSceneEvent("generate", static_cast<uint16_t>(lastTriggerID),
                         sceneCurrentFrame, sceneFrameCount,
                         sceneDurationPerFrame, sceneOptionFlags,
                         sceneInterruptable, sceneStartImmediately,
                         sceneRepeatCount, currentGroup, result);
      if (result > 0 && result < 0xffff) {
        // frame not ready yet, return the time to wait
        mySerum.rotationtimer = result;
        return finishSceneProfile(mySerum.rotationtimer |
                                  FLAG_RETURNED_V2_SCENE);
      }
      if (result != 0xffff) {
        DebugLogSceneEvent(
            "generate-error", static_cast<uint16_t>(lastTriggerID),
            sceneCurrentFrame, sceneFrameCount, sceneDurationPerFrame,
            sceneOptionFlags, sceneInterruptable, sceneStartImmediately,
            sceneRepeatCount, currentGroup, result);
        sceneFrameCount = 0;  // error generating scene frame, stop the scene
        mySerum.rotationtimer = 0;
        sceneNextFrameAtMs = 0;
        ForceNormalFrameRefreshAfterSceneEnd();
        return finishSceneProfile((mySerum.rotationtimer & 0xffff) |
                                  FLAG_RETURNED_V2_SCENE);
      }
      mySerum.rotationtimer = shownFrameMs;
      sceneNextFrameAtMs = now + shownFrameMs;
      Serum_ColorizeWithMetadatav2(sceneFrame, true);
    } else {
      DebugLogSceneEvent("triplet-render", static_cast<uint16_t>(lastTriggerID),
                         sceneCurrentFrame, sceneFrameCount,
                         sceneDurationPerFrame, sceneOptionFlags,
                         sceneInterruptable, sceneStartImmediately,
                         sceneRepeatCount, currentGroup, 0xffff);
    }

    AdvanceSceneFrame();

    if (sceneCurrentFrame >= sceneFrameCount) {
      DebugLogSceneEvent("scene-finished", static_cast<uint16_t>(lastTriggerID),
                         sceneCurrentFrame, sceneFrameCount,
                         sceneDurationPerFrame, sceneOptionFlags,
                         sceneInterruptable, sceneStartImmediately,
                         sceneRepeatCount);
      if (sceneFollowUpId >= 0) {
        // The last frame shows for its time (or the end hold), then the scene
        // that follows starts.
        const uint32_t holdMs = std::max<uint32_t>(
            1,
            sceneEndHoldDurationMs > 0 ? sceneEndHoldDurationMs : shownFrameMs);
        sceneEndHoldUntilMs = now + holdMs;
        mySerum.rotationtimer = holdMs;
        return finishSceneProfile((mySerum.rotationtimer & 0xffff) |
                                  BuildCurrentFrameChangedFlags() |
                                  FLAG_RETURNED_V2_SCENE);
      }
      if (sceneEndHoldDurationMs > 0) {
        sceneEndHoldUntilMs = now + sceneEndHoldDurationMs;
        mySerum.rotationtimer = sceneEndHoldDurationMs;
        return finishSceneProfile((mySerum.rotationtimer & 0xffff) |
                                  FLAG_RETURNED_V2_SCENE);
      }

      sceneFrameCount = 0;  // scene ended
      mySerum.rotationtimer = 0;
      sceneNextFrameAtMs = 0;
      ForceNormalFrameRefreshAfterSceneEnd();
      const uint8_t sceneFinishMode =
          sceneOptionFlags & FLAG_SCENE_FINISH_MODE_MASK;

      switch (sceneFinishMode) {
        case FLAG_SCENE_BLACK_WHEN_FINISHED:
          sceneIsLastForegroundFrame = false;
          sceneIsLastBackgroundFrame = false;
          if (mySerum.frame32)
            memset(mySerum.frame32, 0, 32 * OriginalPlaneWidth());
          if (mySerum.frame64) {
            memset(mySerum.frame64, 0, 64 * mySerum.width64);
            ExtraPlaneNoLongerDerived();
          }
          ReportedOutputNoLongerOnDisplay();
          break;

        case FLAG_SCENE_SHOW_PREVIOUS_FRAME_WHEN_FINISHED:
          sceneIsLastForegroundFrame = false;
          sceneIsLastBackgroundFrame = false;
          if (lastfound < MAX_NUMBER_FRAMES &&
              FrameHasRenderableContent(lastfound)) {
            Serum_ColorizeWithMetadatav2(lastFrame);
          } else {
            if (mySerum.frame32)
              memset(mySerum.frame32, 0, 32 * OriginalPlaneWidth());
            if (mySerum.frame64) {
              memset(mySerum.frame64, 0, 64 * mySerum.width64);
              ExtraPlaneNoLongerDerived();
            }
            ReportedOutputNoLongerOnDisplay();
          }
          break;

        case 0:  // keep the last frame of the scene
        default:
          if (sceneEndHoldDurationMs > 0 && !sceneInterruptable) {
            // autoStart+flag0 for non-interruptable scene means timed
            // end-hold.
            break;
          }
          if (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) {
            sceneIsLastBackgroundFrame = true;
            sceneIsLastForegroundFrame = false;
          } else {
            sceneIsLastForegroundFrame = true;
            sceneIsLastBackgroundFrame = false;
          }
          break;
      }
    }

    return finishSceneProfile((mySerum.rotationtimer & 0xffff) |
                              BuildCurrentFrameChangedFlags() |
                              FLAG_RETURNED_V2_SCENE);
  }

  return finishSceneProfile(0);
}

uint32_t Serum_ApplyRotationsv2(void) {
  uint32_t sceneRotationResult = Serum_RenderScene();
  bool sceneIsActive = (sceneRotationResult & FLAG_RETURNED_V2_SCENE) != 0;
  bool sceneIsBackground =
      (sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) == FLAG_SCENE_AS_BACKGROUND;
  if (sceneIsActive && !sceneIsBackground) {
    // Foreground scenes own the output; no parallel color rotations.
    return sceneRotationResult;
  }

  uint32_t sceneTimer = sceneRotationResult & 0xffff;
  uint32_t isrotation = sceneRotationResult & (FLAG_RETURNED_V2_ROTATED32 |
                                               FLAG_RETURNED_V2_ROTATED64);

  // rotation[0] = number of colors in rotation
  // rotation[1] = delay in ms between each color change
  // rotation[2..n] = color indexes

  uint32_t sizeframe;
  uint32_t now = GetMonotonicTimeMs();
  if (mySerum.frame32 && (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK)) {
    sizeframe = 32 * OriginalPlaneWidth();
    if (mySerum.modifiedelements32)
      memset(mySerum.modifiedelements32, 0, sizeframe);
    for (int ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
      if (mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION] == 0 ||
          mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1] == 0)
        continue;
      uint32_t elapsed = now - colorshiftinittime32[ti];
      if (elapsed >=
          (uint32_t)(mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1])) {
        colorshifts32[ti]++;
        colorshifts32[ti] %=
            mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION];
        colorshiftinittime32[ti] = now;
        colorrotnexttime32[ti] =
            now + mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION + 1];
        if (mySerum.flags & FLAG_RETURNED_32P_FRAME_OK) {
          isrotation |= FLAG_RETURNED_V2_ROTATED32;
        }
        for (uint32_t tj = 0; tj < sizeframe; tj++) {
          if (mySerum.rotationsinframe32[tj * 2] == ti) {
            // if we have a pixel which is part of this rotation, we modify it
            mySerum.frame32[tj] =
                mySerum.rotations32
                    [ti * MAX_LENGTH_COLOR_ROTATION + 2 +
                     (mySerum.rotationsinframe32[tj * 2 + 1] +
                      colorshifts32[ti]) %
                         mySerum.rotations32[ti * MAX_LENGTH_COLOR_ROTATION]];
            if (mySerum.modifiedelements32) mySerum.modifiedelements32[tj] = 1;
          }
        }
      }
    }
  }
  if (mySerum.frame64 && (mySerum.flags & FLAG_RETURNED_64P_FRAME_OK)) {
    sizeframe = 64 * mySerum.width64;
    if (mySerum.modifiedelements64)
      memset(mySerum.modifiedelements64, 0, sizeframe);
    for (int ti = 0; ti < MAX_COLOR_ROTATION_V2; ti++) {
      if (mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION] == 0 ||
          mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1] == 0)
        continue;
      uint32_t elapsed = now - colorshiftinittime64[ti];
      if (elapsed >=
          (uint32_t)(mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1])) {
        colorshifts64[ti]++;
        colorshifts64[ti] %=
            mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION];
        colorshiftinittime64[ti] = now;
        colorrotnexttime64[ti] =
            now + mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION + 1];
        isrotation |= FLAG_RETURNED_V2_ROTATED64;
        for (uint32_t tj = 0; tj < sizeframe; tj++) {
          if (mySerum.rotationsinframe64[tj * 2] == ti) {
            // if we have a pixel which is part of this rotation, we modify it
            mySerum.frame64[tj] =
                mySerum.rotations64
                    [ti * MAX_LENGTH_COLOR_ROTATION + 2 +
                     (mySerum.rotationsinframe64[tj * 2 + 1] +
                      colorshifts64[ti]) %
                         mySerum.rotations64[ti * MAX_LENGTH_COLOR_ROTATION]];
            if (mySerum.modifiedelements64) mySerum.modifiedelements64[tj] = 1;
          }
        }
      }
    }
  }

  uint32_t rotationTimer = Calc_Next_Rotationv2(now) &
                           0xffff;  // can't be more than 2048ms, so val is
                                    // contained in the lower word of val
  if (rotationTimer > 2048)
    rotationTimer = 0;  // more than 2048ms is not possible, stop the rotation

  uint32_t nextTimer = 0;
  if (sceneTimer == 0)
    nextTimer = rotationTimer;
  else if (rotationTimer == 0)
    nextTimer = sceneTimer;
  else
    nextTimer = std::min(sceneTimer, rotationTimer);

  mySerum.rotationtimer = nextTimer;
  return mySerum.rotationtimer | isrotation |
         (sceneIsActive ? FLAG_RETURNED_V2_SCENE : 0);
}

SERUM_API uint32_t Serum_Rotate(void) {
  SERUM_API_GUARD_START("Serum_Rotate")
  if (g_serumData.SerumVersion == SERUM_V2) {
    ++g_notice.colorizeDepth;
    uint32_t result = 0;
    try {
      result = Serum_ApplyRotationsv2();
    } catch (...) {
      --g_notice.colorizeDepth;
      throw;
    }
    --g_notice.colorizeDepth;
    // A scene step renders the frame again.
    DrawNoticeTextIfShowing();
    return result;
  }
  return 0;
  SERUM_API_GUARD_END("Serum_Rotate", 0)
}

SERUM_API void Serum_DisableColorization() {
  SERUM_API_GUARD_START("Serum_DisableColorization")
  enabled = false;
  SERUM_API_GUARD_END_VOID("Serum_DisableColorization")
}

SERUM_API void Serum_EnableColorization() {
  SERUM_API_GUARD_START("Serum_EnableColorization")
  enabled = true;
  SERUM_API_GUARD_END_VOID("Serum_EnableColorization")
}

SERUM_API void Serum_DisablePupTriggers(void) {
  SERUM_API_GUARD_START("Serum_DisablePupTriggers")
  keepTriggersInternal = true;
  SERUM_API_GUARD_END_VOID("Serum_DisablePupTriggers")
}

SERUM_API void Serum_EnablePupTrigers(void) {
  SERUM_API_GUARD_START("Serum_EnablePupTrigers")
  keepTriggersInternal = false;
  SERUM_API_GUARD_END_VOID("Serum_EnablePupTrigers")
}

SERUM_API bool Serum_GetRuntimeMetadata(Serum_Runtime_Metadata* metadata) {
  SERUM_API_GUARD_START("Serum_GetRuntimeMetadata")
  if (metadata == nullptr) {
    return false;
  }

  if (metadata->size != 0 && metadata->size < sizeof(Serum_Runtime_Metadata)) {
    return false;
  }

  memset(metadata, 0, sizeof(*metadata));
  metadata->size = sizeof(*metadata);
  metadata->serumVersion = mySerum.SerumVersion;
  metadata->frameID = mySerum.frameID;
  metadata->triggerID = mySerum.triggerID;
  metadata->rotationtimer = mySerum.rotationtimer;
  metadata->featureFlags = BuildRuntimeFeatureFlags(mySerum.frameID);
  return true;
  SERUM_API_GUARD_END("Serum_GetRuntimeMetadata", false)
}

SERUM_API uint32_t
Serum_GetLightEffects(Serum_Light_Effect effects[SERUM_LIGHT_CHANNELS]) {
  SERUM_API_GUARD_START("Serum_GetLightEffects")
  if (effects == nullptr) return 0;
  const uint32_t mask = lightPendingMask;
  for (uint32_t channel = 0; channel < SERUM_LIGHT_CHANNELS; ++channel) {
    if (mask & (1u << channel)) effects[channel] = lightPending[channel];
  }
  lightPendingMask = 0;
  return mask;
  SERUM_API_GUARD_END("Serum_GetLightEffects", 0)
}

SERUM_API uint32_t
Serum_GetDefaultLightEffects(Serum_Light_Effect effects[SERUM_LIGHT_CHANNELS]) {
  SERUM_API_GUARD_START("Serum_GetDefaultLightEffects")
  if (effects == nullptr || !g_serumData.hasLights) return 0;
  for (uint32_t channel = 0; channel < SERUM_LIGHT_CHANNELS; ++channel) {
    SerumLightAction action = g_serumData.lightDefaults[channel];
    // A channel without a default is off.
    if (action.kind == SERUM_LIGHT_UNCHANGED) action.kind = SERUM_LIGHT_OFF;
    g_serumData.ResolveLightAction(action, effects[channel]);
  }
  return (1u << SERUM_LIGHT_CHANNELS) - 1;
  SERUM_API_GUARD_END("Serum_GetDefaultLightEffects", 0)
}

SERUM_API uint32_t Serum_GetDofEvents(Serum_Dof_Event* events,
                                      uint32_t capacity) {
  SERUM_API_GUARD_START("Serum_GetDofEvents")
  if (events == nullptr) return 0;
  uint32_t count = 0;
  while (count < capacity && !dofPending.empty()) {
    events[count++] = dofPending.front();
    dofPending.pop_front();
  }
  return count;
  SERUM_API_GUARD_END("Serum_GetDofEvents", 0)
}

SERUM_API bool Serum_Scene_ParseCSV(const char* const csv_filename) {
  SERUM_API_GUARD_START("Serum_Scene_ParseCSV")
  if (!g_serumData.sceneGenerator) return false;
  return g_serumData.sceneGenerator->parseCSV(csv_filename);
  SERUM_API_GUARD_END("Serum_Scene_ParseCSV", false)
}

SERUM_API bool Serum_Scene_GenerateDump(const char* const dump_filename,
                                        int id) {
  SERUM_API_GUARD_START("Serum_Scene_GenerateDump")
  if (!g_serumData.sceneGenerator) return false;
  return g_serumData.sceneGenerator->generateDump(dump_filename, id);
  SERUM_API_GUARD_END("Serum_Scene_GenerateDump", false)
}

SERUM_API bool Serum_Scene_GetInfo(uint16_t sceneId, uint16_t* frameCount,
                                   uint16_t* durationPerFrame,
                                   bool* interruptable, bool* startImmediately,
                                   uint8_t* repeat, uint8_t* sceneOptions) {
  SERUM_API_GUARD_START("Serum_Scene_GetInfo")
  if (!g_serumData.sceneGenerator) return false;
  return g_serumData.sceneGenerator->getSceneInfo(
      sceneId, *frameCount, *durationPerFrame, *interruptable,
      *startImmediately, *repeat, *sceneOptions);
  SERUM_API_GUARD_END("Serum_Scene_GetInfo", false)
}

SERUM_API bool Serum_Scene_GenerateFrame(uint16_t sceneId, uint16_t frameIndex,
                                         uint8_t* buffer, int group) {
  SERUM_API_GUARD_START("Serum_Scene_GenerateFrame")
  if (!g_serumData.sceneGenerator) return false;
  return (0xffff == g_serumData.sceneGenerator->generateFrame(
                        sceneId, frameIndex, buffer, group, true));
  SERUM_API_GUARD_END("Serum_Scene_GenerateFrame", false)
}

// Makes sceneId the running scene, at its first frame (or where a resumed run
// stopped), and reports its trigger. False, changing nothing, for a scene the
// colorization does not have.
static bool StartScene(uint16_t sceneId, uint32_t now) {
  uint16_t frameCount = 0;
  uint16_t durationPerFrame = 0;
  bool interruptable = false;
  bool startImmediately = false;
  uint8_t repeat = 0;
  uint8_t options = 0;

  if (!g_serumData.sceneGenerator->getSceneInfo(
          sceneId, frameCount, durationPerFrame, interruptable,
          startImmediately, repeat, options)) {
    return false;
  }
  scenePendingId = -1;

  if (sceneFrameCount > 0 &&
      (sceneOptionFlags & FLAG_SCENE_RESUME_IF_RETRIGGERED) ==
          FLAG_SCENE_RESUME_IF_RETRIGGERED &&
      lastTriggerID < 0xffffffff && sceneCurrentFrame < sceneFrameCount) {
    g_sceneResumeState[lastTriggerID] = {sceneCurrentFrame, now, sceneBackward};
  }

  sceneFrameCount = frameCount;
  sceneDurationPerFrame = durationPerFrame;
  sceneInterruptable = interruptable;
  sceneStartImmediately = startImmediately;
  sceneRepeatCount = repeat;
  sceneOptionFlags = options;
  if ((sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
      FLAG_SCENE_AS_BACKGROUND) {
    sceneStartImmediately = false;
  } else {
    StopV2ColorRotations();
  }
  ConfigureSceneEndHold(sceneId, sceneInterruptable, sceneOptionFlags);
  sceneIsLastForegroundFrame = false;
  sceneIsLastBackgroundFrame = false;
  sceneCurrentFrame = 0;
  sceneBackward = false;
  sceneNextFrameAtMs = 0;

  if ((sceneOptionFlags & FLAG_SCENE_RESUME_IF_RETRIGGERED) ==
      FLAG_SCENE_RESUME_IF_RETRIGGERED) {
    auto it = g_sceneResumeState.find(sceneId);
    if (it != g_sceneResumeState.end()) {
      if ((now - it->second.timestampMs) <= SCENE_RESUME_WINDOW_MS &&
          it->second.nextFrame < sceneFrameCount) {
        sceneCurrentFrame = it->second.nextFrame;
        sceneBackward = it->second.backward;
      }
      g_sceneResumeState.erase(it);
    }
  } else {
    g_sceneResumeState.erase(sceneId);
  }

  lastTriggerID = sceneId;
  lasttriggerTimestamp = now;
  mySerum.triggerID = sceneId;
  if (keepTriggersInternal || mySerum.triggerID >= PUP_TRIGGER_MAX_THRESHOLD) {
    mySerum.triggerID = 0xffffffff;
  }

  sceneFollowUpId = g_serumData.sceneGenerator->nextSceneId(sceneId);
  return true;
}

static bool StartFollowUpScene(uint32_t now) {
  if (sceneFollowUpId < 0) return false;
  const uint16_t followUp = static_cast<uint16_t>(sceneFollowUpId);
  sceneFollowUpId = -1;
  sceneFrameCount = 0;
  if (!StartScene(followUp, now)) return false;
  DebugLogSceneEvent("follow-up", followUp, sceneCurrentFrame, sceneFrameCount,
                     sceneDurationPerFrame, sceneOptionFlags,
                     sceneInterruptable, sceneStartImmediately,
                     sceneRepeatCount);
  return true;
}

SERUM_API uint32_t Serum_Scene_Trigger(uint16_t sceneId) {
  SERUM_API_GUARD_START("Serum_Scene_Trigger")
  if (!g_serumData.sceneGenerator || g_serumData.SerumVersion != SERUM_V2) {
    return 0;
  }

  // Do not interrupt an already running non-interruptable scene, unless it's
  // the same scene being retriggered and we are allowed to resume it.
  if (sceneFrameCount > 0 &&
      (sceneCurrentFrame < sceneFrameCount || sceneEndHoldUntilMs > 0) &&
      !sceneInterruptable && sceneId != lastTriggerID) {
    uint32_t wait =
        mySerum.rotationtimer ? mySerum.rotationtimer : sceneDurationPerFrame;
    return (wait & 0xffff) | FLAG_RETURNED_V2_SCENE;
  }

  const uint32_t now = GetMonotonicTimeMs();
  if (!StartScene(sceneId, now)) {
    return 0;
  }

  if (sceneStartImmediately || ((sceneOptionFlags & FLAG_SCENE_AS_BACKGROUND) ==
                                FLAG_SCENE_AS_BACKGROUND)) {
    return Serum_RenderScene();
  }

  mySerum.rotationtimer = sceneDurationPerFrame;
  return (mySerum.rotationtimer & 0xffff) | FLAG_RETURNED_V2_SCENE;
  SERUM_API_GUARD_END("Serum_Scene_Trigger", 0)
}

SERUM_API void Serum_Scene_SetDepth(uint8_t depth) {
  SERUM_API_GUARD_START("Serum_Scene_SetDepth")
  if (g_serumData.sceneGenerator) g_serumData.sceneGenerator->setDepth(depth);
  SERUM_API_GUARD_END_VOID("Serum_Scene_SetDepth")
}

SERUM_API int Serum_Scene_GetDepth(void) {
  SERUM_API_GUARD_START("Serum_Scene_GetDepth")
  if (!g_serumData.sceneGenerator) return 0;
  return g_serumData.sceneGenerator->getDepth();
  SERUM_API_GUARD_END("Serum_Scene_GetDepth", 0)
}

SERUM_API bool Serum_Scene_IsActive(void) {
  SERUM_API_GUARD_START("Serum_Scene_IsActive")
  if (!g_serumData.sceneGenerator) return false;
  return g_serumData.sceneGenerator->isActive();
  SERUM_API_GUARD_END("Serum_Scene_IsActive", false)
}

SERUM_API void Serum_Scene_Reset(void) {
  SERUM_API_GUARD_START("Serum_Scene_Reset")
  if (g_serumData.sceneGenerator) g_serumData.sceneGenerator->Reset();
  SERUM_API_GUARD_END_VOID("Serum_Scene_Reset")
}
