// license:GPLv3+

// Writes the high scores of a running PinMAME game to a JSON file: once when the game starts, then each time they change.
//
// It needs nothing from the PinMAME plugin beyond what it already publishes: libpinmame exposes the states decoded from the
// machine memory through its memory map (PMPI_GROUP_GAMESTATE) as controller state sources, which any plugin may consume.
// The 'high_scores' section of the map gives one state per field, described as 'high_scores\<field>\<short label>' and named
// after the entry's label. These states are polled, on the main thread, once per second.

#include "plugins/MsgPlugin.h"
#include "plugins/VPXPlugin.h"
#include "plugins/ControllerPlugin.h"
#include "plugins/LoggingPlugin.h"
#include "plugins/PluginStrings.h"
#include "pinmame/PinMAMEPlugin.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace std::string_literals;
using namespace std::string_view_literals;
using namespace PinballPlugin::Controller;

namespace HighScoreExport {

static const MsgPluginAPI* msgApi = nullptr;
static uint32_t endpointId = 0;
static std::filesystem::path prefPath;
static unsigned int readMemoryId = 0;

MSGPI_FILE_VAL_SETTING(outputFileProp, "OutputFile", "Output file", "JSON file written when high scores change (empty = highscores.json in the VPX preference folder)", true, "", "json", 1024);

LPI_USE_CPP();
#define LOGI HighScoreExport::LPI_LOGI_CPP
#define LOGE HighScoreExport::LPI_LOGE_CPP

LPI_IMPLEMENT_CPP // Implement shared log support

struct HighScoreEntry
{
   std::string label; // 'Grand Champion'
   std::string shortLabel; // 'GC' (the label if the map gives no short label)
   std::string initials; // Empty if the machine records none
   double score = 0.;
   bool operator==(const HighScoreEntry&) const = default;
};

// PinMAME controllers and the memory map states of their running game. Both lists are only mutated on the main thread.
static std::unique_ptr<CtrlItemConsumer<ControllerDef>> controllers;
static std::unique_ptr<CtrlItemConsumer<StateSrcId>> stateSources;

// Main thread only
static std::string gameId; // Game being watched (copied, the controller list may change)
static bool watching = false; // A game with high scores in its memory map is running
static bool pollQueued = false;
static bool unloading = false;
static std::vector<HighScoreEntry> lastWritten; // Scores last written to the file
static std::optional<std::vector<HighScoreEntry>> pendingScores; // Changed scores seen once, written if the next poll reads them again

static constexpr std::string_view highScoresPrefix = "high_scores\\"sv;

static bool HasHighScores(const StateSrcId& src)
{
   return std::any_of(src.stateDefs, src.stateDefs + (src.stateDefs ? src.nStates : 0u),
      [](const StateDef& def) { return def.desc != nullptr && std::string_view(def.desc).starts_with(highScoresPrefix); });
}

// Memory map states of the first PinMAME game that has high scores. Must be called inside stateSources->With
static const StateSrcId* FindGameStates(const std::vector<StateSrcId>& items)
{
   const auto it = std::ranges::find_if(items, [](const StateSrcId& src) { return src.id.resId == PMPI_GROUP_GAMESTATE && HasHighScores(src); });
   return it == items.end() ? nullptr : &*it;
}

// libpinmame's memory map getters read the live machine memory and are only valid while the machine is running (they assert so),
// but it may register its states after the machine was stopped (late game start notification). Its memory read handler checks
// the emulation is running, so a 1 byte read tells whether the states can be read.
static bool IsMachineRunning()
{
   uint8_t data = 0;
   PinMAMEReadMemoryMsg msg { 1, 0, 1, &data, 0 };
   msgApi->BroadcastMsg(endpointId, readMemoryId, &msg);
   return msg.read == 1;
}

// Rebuild the entries from the 'high_scores' states, pairing the fields that share a label and short label, sorted by descending score.
// Must be called on the main thread, inside stateSources->With: the getters read the machine memory unsynchronized and the
// string ones return a buffer reused by the next call.
static std::vector<HighScoreEntry> DecodeHighScores(const StateSrcId& src)
{
   std::vector<HighScoreEntry> scores;
   for (unsigned int i = 0; i < src.nStates; i++)
   {
      const StateDef& def = src.stateDefs[i];
      if (def.GetState == nullptr || def.desc == nullptr)
         continue;
      const std::string_view path = def.desc;
      if (!path.starts_with(highScoresPrefix))
         continue;
      const size_t sep = path.find('\\', highScoresPrefix.length());
      if (sep == std::string_view::npos)
         continue;
      const std::string_view field = path.substr(highScoresPrefix.length(), sep - highScoresPrefix.length());
      if (field != "score"sv && field != "initials"sv)
         continue;
      const std::string shortLabel(path.substr(sep + 1));
      const std::string label = def.name ? def.name : "";

      auto it = std::ranges::find_if(scores, [&](const HighScoreEntry& e) { return e.shortLabel == shortLabel && e.label == label; });
      if (it == scores.end())
      {
         scores.push_back({ label, shortLabel, {}, 0. });
         it = scores.end() - 1;
      }

      if (def.dataFormat == CTLPI_STATE_FORMAT_STRING)
      {
         const char* str = nullptr;
         def.GetState(def.callContext, &str); // Owned by libpinmame and reused by the next call: copied right away
         if (field == "initials"sv && str)
            it->initials = str;
      }
      else if (field == "score"sv)
      {
         union { uint8_t u8; uint16_t u16; uint32_t u32; uint64_t u64; int8_t i8; int16_t i16; int32_t i32; int64_t i64; float f; double d; } v {};
         def.GetState(def.callContext, &v);
         switch (def.dataFormat)
         {
         case CTLPI_STATE_FORMAT_UINT8: it->score = v.u8; break;
         case CTLPI_STATE_FORMAT_UINT16: it->score = v.u16; break;
         case CTLPI_STATE_FORMAT_UINT32: it->score = v.u32; break;
         case CTLPI_STATE_FORMAT_UINT64: it->score = static_cast<double>(v.u64); break;
         case CTLPI_STATE_FORMAT_INT8: it->score = v.i8; break;
         case CTLPI_STATE_FORMAT_INT16: it->score = v.i16; break;
         case CTLPI_STATE_FORMAT_INT32: it->score = v.i32; break;
         case CTLPI_STATE_FORMAT_INT64: it->score = static_cast<double>(v.i64); break;
         case CTLPI_STATE_FORMAT_FLOAT: it->score = v.f; break;
         case CTLPI_STATE_FORMAT_DOUBLE: it->score = v.d; break;
         default: break;
         }
      }
   }
   std::stable_sort(scores.begin(), scores.end(), [](const HighScoreEntry& a, const HighScoreEntry& b) { return a.score > b.score; });
   return scores;
}

// Scores of the watched game, or nothing if it is not running anymore
static std::optional<std::vector<HighScoreEntry>> ReadHighScores()
{
   if (!IsMachineRunning())
      return std::nullopt;
   return stateSources->With(
      [](const std::vector<StateSrcId>& items) -> std::optional<std::vector<HighScoreEntry>>
      {
         const StateSrcId* src = FindGameStates(items);
         return src ? std::optional(DecodeHighScores(*src)) : std::nullopt;
      });
}

static std::string JsonEscape(const std::string& text)
{
   std::string out;
   for (const char ch : text)
   {
      const unsigned char c = static_cast<unsigned char>(ch);
      switch (c)
      {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
         if (c < 0x20)
            out += std::format("\\u{:04x}", c);
         else
            out += static_cast<char>(c);
      }
   }
   return out;
}

static std::filesystem::path GetOutputPath()
{
   const std::string configured = outputFileProp_Get();
   if (!configured.empty())
      return PluginStrings::PathFromUTF8(configured);
   return prefPath / "highscores.json";
}

static void WriteHighScores(const std::vector<HighScoreEntry>& scores, const char* reason)
{
   std::string json = "{\n";
   json += std::format("  \"game\": \"{}\",\n", JsonEscape(std::string(CtrlGetGameKey(gameId.c_str()))));
   json += std::format("  \"timestamp\": \"{:%FT%TZ}\",\n", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
   json += std::format("  \"reason\": \"{}\",\n", reason);
   json += "  \"highScores\": [";
   for (size_t i = 0; i < scores.size(); i++)
   {
      const HighScoreEntry& e = scores[i];
      json += i == 0 ? "\n" : ",\n";
      json += std::format("    {{ \"label\": \"{}\", \"shortLabel\": \"{}\", \"initials\": \"{}\", \"score\": {:.0f} }}",
         JsonEscape(e.label), JsonEscape(e.shortLabel), JsonEscape(e.initials), e.score);
   }
   json += scores.empty() ? "]\n}\n" : "\n  ]\n}\n";

   // Write then rename, so that external readers never see a partial file
   const std::filesystem::path path = GetOutputPath();
   std::filesystem::path tmpPath = path;
   tmpPath += ".tmp";
   {
      std::ofstream file(tmpPath, std::ios::binary | std::ios::trunc);
      if (!file.is_open() || !file.write(json.data(), static_cast<std::streamsize>(json.size())))
      {
         LOGE("Failed to write high scores to "s + PluginStrings::PathToUTF8(tmpPath));
         return;
      }
   }
   std::error_code ec;
   std::filesystem::rename(tmpPath, path, ec);
   if (ec)
   {
      LOGE("Failed to write high scores to "s + PluginStrings::PathToUTF8(path) + ": "s + ec.message());
      return;
   }
   LOGI("High scores ("s + reason + ") written to "s + PluginStrings::PathToUTF8(path));
}

// Main thread, once per second while a game is watched. A change is only written once two consecutive polls read it identically:
// the machine memory is read unsynchronized with the emulation thread, and machines rewrite their table in several steps
// (shifting entries, then initials), so a single read may catch a torn or intermediate state.
static void MSGPIAPI Poll(void*)
{
   pollQueued = false;
   if (unloading || !watching)
      return;
   if (std::optional<std::vector<HighScoreEntry>> current = ReadHighScores(); current)
   {
      if (*current == lastWritten)
         pendingScores.reset(); // Transient difference, gone again
      else if (!pendingScores || *pendingScores != *current)
         pendingScores = std::move(*current); // First sighting: wait for the next poll to confirm it
      else
      {
         pendingScores.reset();
         lastWritten = std::move(*current);
         WriteHighScores(lastWritten, "changed");
      }
   }
   pollQueued = true;
   msgApi->RunOnMainThread(endpointId, 1., Poll, nullptr);
}

// Main thread, after the state sources changed: start watching a game whose memory map has high scores, or stop
static void OnStateSourcesChanged()
{
   watching = false;
   pendingScores.reset();
   lastWritten.clear();
   if (unloading)
      return;
   std::optional<uint32_t> gameEndpoint;
   stateSources->With([&gameEndpoint](const std::vector<StateSrcId>& items)
      {
         if (const StateSrcId* src = FindGameStates(items); src)
            gameEndpoint = src->id.endpointId;
      });
   if (!gameEndpoint)
      return;
   gameId.clear();
   controllers->With([&gameEndpoint](const std::vector<ControllerDef>& items)
      {
         if (const auto it = std::ranges::find_if(items, [&](const ControllerDef& c) { return c.endpointId == *gameEndpoint; }); it != items.end())
            gameId = it->gameId;
      });
   std::optional<std::vector<HighScoreEntry>> initial = ReadHighScores();
   if (!initial)
      return; // States of a machine that is not running
   watching = true;
   lastWritten = std::move(*initial);
   WriteHighScores(lastWritten, "start");
   if (!pollQueued)
   {
      pollQueued = true;
      msgApi->RunOnMainThread(endpointId, 1., Poll, nullptr);
   }
}

}

using namespace HighScoreExport;

MSGPI_EXPORT void MSGPIAPI HighScoreExportPluginLoad(const uint32_t sessionId, const MsgPluginAPI* api)
{
   msgApi = api;
   endpointId = sessionId;
   unloading = false;
   LPISetup(endpointId, msgApi);

   msgApi->RegisterSetting(endpointId, &outputFileProp);

   VPXPluginAPI* vpxApi = nullptr;
   const unsigned int getVpxApiId = msgApi->GetMsgID(VPXPI_NAMESPACE, VPXPI_MSG_GET_API);
   msgApi->BroadcastMsg(endpointId, getVpxApiId, &vpxApi);
   msgApi->ReleaseMsgID(getVpxApiId);
   if (vpxApi)
   {
      VPXInfo vpxInfo {};
      vpxApi->GetVpxInfo(&vpxInfo);
      prefPath = PluginStrings::PathFromNative(vpxInfo.prefPath ? vpxInfo.prefPath : "");
   }

   readMemoryId = msgApi->GetMsgID(PMPI_NAMESPACE, PMPI_READ_MEMORY);

   // PinMAME controllers only (their game ids start with 'pinmame::'), and the state sources they publish
   controllers = std::make_unique<CtrlItemConsumer<ControllerDef>>(
      msgApi, endpointId, CTLPI_CONTROLLERS_GET_MSG, CTLPI_CONTROLLERS_ON_CHG_MSG,
      [](std::vector<ControllerDef>& items) { std::erase_if(items, [](const ControllerDef& c) { return !std::string_view(c.gameId).starts_with(PMPI_GAMEID_PREFIX); }); },
      nullptr,
      []() { if (stateSources) stateSources->Refresh(); });
   stateSources = std::make_unique<CtrlItemConsumer<StateSrcId>>(
      msgApi, endpointId, CTLPI_STATE_GET_SRC_MSG, CTLPI_STATE_ON_SRC_CHG_MSG,
      [](std::vector<StateSrcId>& items)
      {
         controllers->With([&items](const std::vector<ControllerDef>& ctrls)
            { std::erase_if(items, [&ctrls](const StateSrcId& src) { return std::ranges::none_of(ctrls, [&src](const ControllerDef& c) { return c.endpointId == src.id.endpointId; }); }); });
      },
      []() { watching = false; }, // Nothing borrowed from the sources is kept between calls: stop polling is enough
      []() { OnStateSourcesChanged(); });
   controllers->Subscribe();
   stateSources->Subscribe();
}

MSGPI_EXPORT void MSGPIAPI HighScoreExportPluginUnload()
{
   // Stop polling first: the flush below runs the pending poll, which then does not queue another one
   unloading = true;
   watching = false;
   msgApi->FlushPendingCallbacks(endpointId);
   stateSources->Unsubscribe();
   controllers->Unsubscribe();
   stateSources = nullptr;
   controllers = nullptr;
   msgApi->ReleaseMsgID(readMemoryId);
   msgApi = nullptr;
}
