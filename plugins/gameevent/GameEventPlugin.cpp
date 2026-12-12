// license:GPLv3+

// Exports the scores of a running PinMAME game to local JSON files:
// - the high score table and the mode champions, written to a JSON file when the emulation starts and each time they change
// - an event log (JSON Lines, one event per line): game start; game end with the final score of each player (whether or not
//   it made the high score table) and what the machine's audits counted during the game; high score table and mode champion
//   changes
//
// It needs nothing from the PinMAME plugin beyond what it already publishes: libpinmame exposes the states decoded from the
// machine memory through its memory map (PMPI_GROUP_GAMESTATE) as controller state sources, which any plugin may consume.
// Each map leaf is a state described as '<section>\<key>\<label>' and named after its label, for example:
//   high_scores\score\GC, high_scores\initials\GC      (named 'Grand Champion')
//   mode_champions\score\Castle Champ, mode_champions\initials\Castle Champ, mode_champions\counter\King #1
//   audits\B.4 FEATURE AUDS.\24\TROLLS! START         (groups and numbering are the machine's own)
//   game_state\game_over\Game Over, game_state\current_ball\Ball, game_state\scores\Player 1, game_state\final_scores\Player 1
// These states are polled, on the main thread, once per second.
//
// Every event, and the high score file, carries a 'version': the format version of what is written, raised whenever a change
// could break an existing reader (fields added to an event do not count).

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

namespace GameEvent {

static const MsgPluginAPI* msgApi = nullptr;
static uint32_t endpointId = 0;
static std::filesystem::path prefPath;
static unsigned int readMemoryId = 0;

MSGPI_FILE_VAL_SETTING(outputFileProp, "OutputFile", "High score file", "JSON file holding the high score table (empty = gameevent/highscores.json in the VPX preference folder)", true, "", "json", 1024);
MSGPI_FILE_VAL_SETTING(eventFileProp, "EventFile", "Event log file", "JSON Lines file events are appended to (empty = gameevent/game-events.jsonl in the VPX preference folder)", true, "", "jsonl", 1024);

LPI_USE_CPP();
#define LOGI GameEvent::LPI_LOGI_CPP
#define LOGW GameEvent::LPI_LOGW_CPP
#define LOGE GameEvent::LPI_LOGE_CPP

LPI_IMPLEMENT_CPP // Implement shared log support

struct HighScoreEntry
{
   std::string label; // 'Grand Champion'
   std::string shortLabel; // 'GC' (the label if the map gives no short label)
   std::string initials; // Empty if the machine records none
   double score = 0.;
   bool operator==(const HighScoreEntry&) const = default;
};

// A mode champion: initials and any number of values (most have a 'score', some a 'counter', 'nth_time'...)
struct ChampionEntry
{
   std::string label; // 'Castle Champion'
   std::string shortLabel; // 'Castle Champ' (the label if the map gives no short label)
   std::string initials;
   std::vector<std::pair<std::string, double>> values; // Map field name, value
   bool operator==(const ChampionEntry&) const = default;
};

// An audit counter of the machine
struct AuditValue
{
   std::string group; // Audit group as the map names it ('B.4 FEATURE AUDS.'), empty if none
   std::string label; // 'TROLLS! START'
   double value = 0.;
};

// One reading of the states of the watched game
struct Snapshot
{
   std::vector<HighScoreEntry> highScores;
   std::vector<ChampionEntry> modeChampions;
   std::vector<AuditValue> audits; // Numeric audits, always in the same order for a given map
   std::optional<bool> gameOver; // Not set if the map has no game_over state
   int currentBall = 0;
   int playerCount = 0;
   std::vector<double> scores; // Score memory, per player
   std::vector<double> finalScores; // Final scores kept by some platforms after a game, per player (empty if not in the map)
   bool ignoreScores = false; // Score memory holds something else (for example the high score shown in attract mode)
};

// PinMAME controllers and the memory map states of their running game. Both lists are only mutated on the main thread.
static std::unique_ptr<CtrlItemConsumer<ControllerDef>> controllers;
static std::unique_ptr<CtrlItemConsumer<StateSrcId>> stateSources;

// Main thread only
static std::string gameId; // Game being watched (copied, the controller list may change)
static bool watching = false; // A game with a memory map is running
static bool pollQueued = false;
static bool unloading = false;

// A table read from the machine (high scores, mode champions), reported once two consecutive polls read the same change: the
// machine rewrites its tables in several steps (shifting entries then initials), and a single unsynchronized read may catch a
// torn or intermediate state
template <typename T> struct ConfirmedTable
{
   std::vector<T> reported; // Last reported content
   std::optional<std::vector<T>> pending; // Changed content seen once

   void Reset(std::vector<T> initial)
   {
      reported = std::move(initial);
      pending.reset();
   }

   // True when a change was confirmed (and is now in 'reported')
   bool Update(std::vector<T> current)
   {
      if (current == reported)
         pending.reset(); // Transient difference, gone again
      else if (!pending || *pending != current)
         pending = std::move(current); // First sighting: wait for the next poll to confirm it
      else
      {
         pending.reset();
         reported = std::move(current);
         return true;
      }
      return false;
   }
};
static ConfirmedTable<HighScoreEntry> highScores;
static ConfirmedTable<ChampionEntry> modeChampions;

// Game tracking. 'game_over' must be read identically on two consecutive polls to be taken into account: it is read
// unsynchronized with the emulation, and machines hold transient values while booting.
enum class GamePhase { Unknown, Attract, Playing };
static GamePhase gamePhase = GamePhase::Unknown;
static std::optional<bool> confirmedGameOver;
static std::optional<bool> candidateGameOver;
static std::chrono::steady_clock::time_point gameStartTime;
static int lastPlayerCount = 0; // Last readings while playing, used if the machine clears them at game over
static std::vector<double> lastScores;
static std::vector<AuditValue> attractAudits; // Audits last read with the game over, the reference a game's counts are taken from
static std::vector<AuditValue> gameStartAudits;
static std::vector<AuditValue> lastAudits; // Last reading while playing
static bool warnedNoGameOver = false;

static constexpr int formatVersion = 1; // Written as 'version' (see the top of this file)

static constexpr std::string_view highScoresPrefix = "high_scores\\"sv;
static constexpr std::string_view gameStatePrefix = "game_state\\"sv;
static constexpr std::string_view modeChampionsPrefix = "mode_champions\\"sv;
static constexpr std::string_view auditsPrefix = "audits\\"sv;
static constexpr std::string_view statePrefixes[] = { highScoresPrefix, gameStatePrefix, modeChampionsPrefix, auditsPrefix };

static std::string_view PrefixOf(const std::string_view path)
{
   const auto it = std::ranges::find_if(statePrefixes, [&](std::string_view prefix) { return path.starts_with(prefix); });
   return it == std::end(statePrefixes) ? ""sv : *it;
}

static bool HasGameStates(const StateSrcId& src)
{
   return std::any_of(src.stateDefs, src.stateDefs + (src.stateDefs ? src.nStates : 0u),
      [](const StateDef& def) { return def.desc != nullptr && (std::string_view(def.desc).starts_with(highScoresPrefix) || std::string_view(def.desc).starts_with(gameStatePrefix)); });
}

// Find or add the entry of a table that has the given label and short label
template <typename T> static T& EntryOf(std::vector<T>& table, const std::string& label, const std::string& shortLabel)
{
   const auto it = std::ranges::find_if(table, [&](const T& e) { return e.shortLabel == shortLabel && e.label == label; });
   if (it != table.end())
      return *it;
   T& entry = table.emplace_back();
   entry.label = label;
   entry.shortLabel = shortLabel;
   return entry;
}

// Memory map states of the first PinMAME game that has some. Must be called inside stateSources->With
static const StateSrcId* FindGameStates(const std::vector<StateSrcId>& items)
{
   const auto it = std::ranges::find_if(items, [](const StateSrcId& src) { return src.id.resId == PMPI_GROUP_GAMESTATE && HasGameStates(src); });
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

static std::optional<double> ReadNumber(const StateDef& def)
{
   union { uint8_t u8; uint16_t u16; uint32_t u32; uint64_t u64; int8_t i8; int16_t i16; int32_t i32; int64_t i64; float f; double d; } v {};
   def.GetState(def.callContext, &v);
   switch (def.dataFormat)
   {
   case CTLPI_STATE_FORMAT_UINT8: return v.u8;
   case CTLPI_STATE_FORMAT_UINT16: return v.u16;
   case CTLPI_STATE_FORMAT_UINT32: return v.u32;
   case CTLPI_STATE_FORMAT_UINT64: return static_cast<double>(v.u64);
   case CTLPI_STATE_FORMAT_INT8: return v.i8;
   case CTLPI_STATE_FORMAT_INT16: return v.i16;
   case CTLPI_STATE_FORMAT_INT32: return v.i32;
   case CTLPI_STATE_FORMAT_INT64: return static_cast<double>(v.i64);
   case CTLPI_STATE_FORMAT_FLOAT: return v.f;
   case CTLPI_STATE_FORMAT_DOUBLE: return v.d;
   default: return std::nullopt;
   }
}

// Read every state of interest once. Must be called on the main thread, inside stateSources->With: the getters read the machine
// memory unsynchronized and the string ones return a buffer reused by the next call.
static Snapshot ReadSnapshot(const StateSrcId& src)
{
   Snapshot snap;
   for (unsigned int i = 0; i < src.nStates; i++)
   {
      const StateDef& def = src.stateDefs[i];
      if (def.GetState == nullptr || def.desc == nullptr)
         continue;
      const std::string_view path = def.desc;
      const std::string_view prefix = PrefixOf(path);
      if (prefix.empty())
         continue;
      const size_t sep = path.find('\\', prefix.length());
      if (sep == std::string_view::npos)
         continue;
      const std::string_view key = path.substr(prefix.length(), sep - prefix.length());
      const std::string label = def.name ? def.name : "";

      // String states return a buffer owned by libpinmame and reused by the next call: copied right away
      const auto readString = [&def]() -> std::string
      {
         const char* str = nullptr;
         def.GetState(def.callContext, &str);
         return str ? str : "";
      };

      if (prefix == auditsPrefix)
      {
         // 'audits\<group...>\<number>\<short label>': numeric counters only (timestamps are not published, a few are text)
         if (def.dataFormat == CTLPI_STATE_FORMAT_STRING)
            continue;
         const std::optional<double> value = ReadNumber(def);
         const size_t numberSep = path.rfind('\\');
         const size_t groupEnd = numberSep == std::string_view::npos ? std::string_view::npos : path.rfind('\\', numberSep - 1);
         if (!value || groupEnd == std::string_view::npos)
            continue;
         const std::string group = groupEnd > prefix.length() ? std::string(path.substr(prefix.length(), groupEnd - prefix.length())) : std::string();
         snap.audits.push_back({ group, label, *value });
         continue;
      }

      if (prefix == modeChampionsPrefix)
      {
         // 'mode_champions\<field>\<short label>': pair the fields that share a label and short label
         ChampionEntry& entry = EntryOf(snap.modeChampions, label, std::string(path.substr(sep + 1)));
         if (key == "initials"sv)
            entry.initials = def.dataFormat == CTLPI_STATE_FORMAT_STRING ? readString() : ""s;
         else if (def.dataFormat != CTLPI_STATE_FORMAT_STRING)
            if (const std::optional<double> value = ReadNumber(def); value)
               entry.values.emplace_back(std::string(key), *value);
         continue;
      }

      if (prefix == gameStatePrefix)
      {
         if (def.dataFormat == CTLPI_STATE_FORMAT_STRING)
            continue;
         const std::optional<double> value = ReadNumber(def);
         if (!value)
            continue;
         // Map entries are sorted by group then name, so 'Player 1'..'Player 4' come in order
         if (key == "game_over"sv)
            snap.gameOver = *value != 0.;
         else if (key == "current_ball"sv)
            snap.currentBall = static_cast<int>(*value);
         else if (key == "player_count"sv)
            snap.playerCount = static_cast<int>(*value);
         else if (key == "ignore_scores"sv)
            snap.ignoreScores = *value != 0.;
         else if (key == "scores"sv)
            snap.scores.push_back(*value);
         else if (key == "final_scores"sv)
            snap.finalScores.push_back(*value);
         continue;
      }

      // High score table: 'high_scores\<field>\<short label>', pair the fields that share a label and short label
      if (key != "score"sv && key != "initials"sv)
         continue;
      HighScoreEntry& entry = EntryOf(snap.highScores, label, std::string(path.substr(sep + 1)));
      if (def.dataFormat == CTLPI_STATE_FORMAT_STRING)
      {
         if (key == "initials"sv)
            entry.initials = readString();
      }
      else if (key == "score"sv)
         entry.score = ReadNumber(def).value_or(0.);
   }
   std::stable_sort(snap.highScores.begin(), snap.highScores.end(), [](const HighScoreEntry& a, const HighScoreEntry& b) { return a.score > b.score; });
   // States come sorted by field then short label, which would put the champions with a 'counter' field first
   std::stable_sort(snap.modeChampions.begin(), snap.modeChampions.end(), [](const ChampionEntry& a, const ChampionEntry& b) { return a.label < b.label; });
   return snap;
}

// States of the watched game, or nothing if it is not running anymore
static std::optional<Snapshot> Read()
{
   if (!IsMachineRunning())
      return std::nullopt;
   return stateSources->With(
      [](const std::vector<StateSrcId>& items) -> std::optional<Snapshot>
      {
         const StateSrcId* src = FindGameStates(items);
         return src ? std::optional(ReadSnapshot(*src)) : std::nullopt;
      });
}

///////////////////////////////////////////////////////////////////////////////
// Output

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

static std::string Timestamp() { return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())); }
static std::string GameKey() { return JsonEscape(std::string(CtrlGetGameKey(gameId.c_str()))); }

static std::string HighScoresJson(const std::vector<HighScoreEntry>& scores, const std::string_view indent)
{
   std::string json = "[";
   for (size_t i = 0; i < scores.size(); i++)
   {
      const HighScoreEntry& e = scores[i];
      json += i == 0 ? "" : ",";
      json += std::format("{}{{ \"label\": \"{}\", \"shortLabel\": \"{}\", \"initials\": \"{}\", \"score\": {:.0f} }}", indent,
         JsonEscape(e.label), JsonEscape(e.shortLabel), JsonEscape(e.initials), e.score);
   }
   json += scores.empty() || !indent.starts_with('\n') ? "]" : "\n  ]"; // Event log lines must stay on one line
   return json;
}

// Unless configured, files go in the plugin's own folder inside the VPX preference folder, created on first use
static std::filesystem::path SettingPath(const std::string& configured, const char* defaultName)
{
   if (!configured.empty())
      return PluginStrings::PathFromUTF8(configured);
   const std::filesystem::path folder = prefPath / "gameevent"sv;
   std::error_code ec;
   std::filesystem::create_directories(folder, ec);
   if (ec)
      LOGE("Failed to create "s + PluginStrings::PathToUTF8(folder) + ": "s + ec.message());
   return folder / defaultName;
}

static std::string ChampionsJson(const std::vector<ChampionEntry>& champions, const std::string_view indent)
{
   std::string json = "[";
   for (size_t i = 0; i < champions.size(); i++)
   {
      const ChampionEntry& e = champions[i];
      json += i == 0 ? "" : ",";
      json += std::format("{}{{ \"label\": \"{}\", \"shortLabel\": \"{}\", \"initials\": \"{}\"", indent, JsonEscape(e.label), JsonEscape(e.shortLabel), JsonEscape(e.initials));
      for (const auto& [field, value] : e.values)
         json += std::format(", \"{}\": {:.0f}", JsonEscape(field), value);
      json += " }";
   }
   json += champions.empty() || !indent.starts_with('\n') ? "]" : "\n  ]"; // Event log lines must stay on one line
   return json;
}

// The high score file holds the machine's current tables: high scores, and mode champions if the map has any
static void WriteHighScoreFile(const char* reason)
{
   std::string json = "{\n";
   json += std::format("  \"version\": {},\n", formatVersion);
   json += std::format("  \"game\": \"{}\",\n", GameKey());
   json += std::format("  \"timestamp\": \"{}\",\n", Timestamp());
   json += std::format("  \"reason\": \"{}\",\n", reason);
   json += "  \"highScores\": " + HighScoresJson(highScores.reported, "\n    ");
   if (!modeChampions.reported.empty())
      json += ",\n  \"modeChampions\": " + ChampionsJson(modeChampions.reported, "\n    ");
   json += "\n}\n";

   // Write then rename, so that external readers never see a partial file
   const std::filesystem::path path = SettingPath(outputFileProp_Get(), "highscores.json");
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
      LOGE("Failed to write high scores to "s + PluginStrings::PathToUTF8(path) + ": "s + ec.message());
}

// Append one event (a JSON object without its braces) as a line of the event log
static void AppendEvent(const std::string& type, const std::string& fields)
{
   const std::string line = std::format("{{\"type\": \"{}\", \"version\": {}, \"timestamp\": \"{}\", \"game\": \"{}\"{}{}}}\n", type, formatVersion, Timestamp(), GameKey(), fields.empty() ? "" : ", ", fields);
   const std::filesystem::path path = SettingPath(eventFileProp_Get(), "game-events.jsonl");
   std::ofstream file(path, std::ios::binary | std::ios::app);
   if (!file.is_open() || !file.write(line.data(), static_cast<std::streamsize>(line.size())))
      LOGE("Failed to append to "s + PluginStrings::PathToUTF8(path));
}

// Labels of the entries that differ between two versions of a table (added, removed or changed)
template <typename T> static std::string ChangedLabelsJson(const std::vector<T>& before, const std::vector<T>& after)
{
   std::vector<std::string> labels;
   for (const T& e : after)
      if (std::ranges::find(before, e) == before.end())
         labels.push_back(e.label);
   std::string json = "[";
   for (size_t i = 0; i < labels.size(); i++)
      json += std::format("{}\"{}\"", i == 0 ? "" : ", ", JsonEscape(labels[i]));
   return json + "]";
}

static void OnHighScores(const char* reason, const std::vector<HighScoreEntry>* before = nullptr)
{
   WriteHighScoreFile(reason);
   AppendEvent("high_scores", std::format("\"reason\": \"{}\"{}, \"highScores\": {}", reason,
      before ? ", \"changed\": "s + ChangedLabelsJson(*before, highScores.reported) : ""s, HighScoresJson(highScores.reported, " ")));
   LOGI("High scores ("s + reason + ") exported"s);
}

static void OnModeChampions(const char* reason, const std::vector<ChampionEntry>* before = nullptr)
{
   WriteHighScoreFile(reason);
   AppendEvent("mode_champions", std::format("\"reason\": \"{}\"{}, \"modeChampions\": {}", reason,
      before ? ", \"changed\": "s + ChangedLabelsJson(*before, modeChampions.reported) : ""s, ChampionsJson(modeChampions.reported, " ")));
   LOGI("Mode champions ("s + reason + ") exported"s);
}

// What the machine's audits counted between two readings: the counters that changed, with how much
static std::string AuditDiffJson(const std::vector<AuditValue>& before, const std::vector<AuditValue>& after)
{
   std::string json = "[";
   bool first = true;
   // Both readings come from the same map, so the same audits in the same order; checked anyway
   for (size_t i = 0; i < before.size() && i < after.size(); i++)
   {
      if (before[i].group != after[i].group || before[i].label != after[i].label || before[i].value == after[i].value)
         continue;
      json += std::format("{}{{ \"group\": \"{}\", \"label\": \"{}\", \"count\": {:.0f} }}", first ? "" : ", ", JsonEscape(after[i].group), JsonEscape(after[i].label), after[i].value - before[i].value);
      first = false;
   }
   return json + "]";
}

static void OnGameEnd(int playerCount, const std::vector<double>& scores, const std::vector<AuditValue>& audits, bool complete)
{
   const int players = std::clamp(playerCount, 1, std::max(1, static_cast<int>(scores.size())));
   std::string list = "[";
   for (int i = 0; i < players && i < static_cast<int>(scores.size()); i++)
      list += std::format("{}{{ \"player\": {}, \"score\": {:.0f} }}", i == 0 ? "" : ", ", i + 1, scores[i]);
   list += "]";
   const auto duration = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - gameStartTime).count();
   std::string fields = std::format("\"complete\": {}, \"duration\": {}, \"players\": {}, \"scores\": {}", complete ? "true" : "false", duration, players, list);
   if (!gameStartAudits.empty())
      fields += ", \"audits\": " + AuditDiffJson(gameStartAudits, audits);
   AppendEvent("game_end", fields);
   LOGI(std::format("Game ended ({}), {} player(s)", complete ? "game over" : "emulation stopped", players));
}

///////////////////////////////////////////////////////////////////////////////
// Change detection

static void UpdateTables(Snapshot& snap)
{
   if (std::vector<HighScoreEntry> before = highScores.reported; highScores.Update(std::move(snap.highScores)))
      OnHighScores("changed", &before);
   if (std::vector<ChampionEntry> before = modeChampions.reported; modeChampions.Update(std::move(snap.modeChampions)))
      OnModeChampions("changed", &before);
}

static int PlayerCount(const Snapshot& snap)
{
   if (snap.playerCount >= 1 && snap.playerCount <= static_cast<int>(snap.scores.size()))
      return snap.playerCount;
   // Not decodable: count the players that scored
   int n = 0;
   for (size_t i = 0; i < snap.scores.size(); i++)
      if (snap.scores[i] > 0.)
         n = static_cast<int>(i) + 1;
   return n;
}

// Game start and end, from the game_over state: a game starts when it turns false (with a ball in play) after the machine was
// seen in attract mode, and ends when it turns true again
static void UpdateGame(const Snapshot& snap)
{
   if (!snap.gameOver)
   {
      if (!warnedNoGameOver)
         LOGW("The memory map of '"s + gameId + "' has no game_over state: game start and end are not reported"s);
      warnedNoGameOver = true;
      return;
   }
   if (gamePhase == GamePhase::Playing && !*snap.gameOver)
   {
      lastAudits = snap.audits;
      if (!snap.ignoreScores)
      {
         lastScores = snap.scores;
         lastPlayerCount = PlayerCount(snap);
      }
   }
   else if (gamePhase != GamePhase::Playing && *snap.gameOver)
      attractAudits = snap.audits; // Taken before a game starts: game_over may only be seen false a poll or two after the start
   if (confirmedGameOver != snap.gameOver)
   {
      if (candidateGameOver != snap.gameOver)
      {
         candidateGameOver = snap.gameOver; // First sighting: wait for the next poll to confirm it
         return;
      }
      candidateGameOver.reset();
      confirmedGameOver = snap.gameOver;
      if (*snap.gameOver)
      {
         if (gamePhase == GamePhase::Playing)
         {
            // Final scores: the platform's own copy if it keeps one, else the score memory, else the last reading while playing
            const auto any = [](const std::vector<double>& v) { return std::ranges::any_of(v, [](double s) { return s > 0.; }); };
            const std::vector<double>& scores = any(snap.finalScores) ? snap.finalScores : (!snap.ignoreScores && any(snap.scores)) ? snap.scores : lastScores;
            OnGameEnd(lastPlayerCount, scores, snap.audits, true);
         }
         gamePhase = GamePhase::Attract;
         return;
      }
   }
   else
      candidateGameOver.reset();

   // game_over is confirmed false: a game starts once a ball is in play (the ball counter may be set a bit after game_over
   // turned false), but only after the machine was seen in attract mode, not on transient values while it boots
   if (gamePhase == GamePhase::Attract && !*confirmedGameOver && snap.currentBall >= 1)
   {
      gamePhase = GamePhase::Playing;
      gameStartTime = std::chrono::steady_clock::now();
      lastScores = snap.scores;
      lastPlayerCount = PlayerCount(snap);
      gameStartAudits = attractAudits;
      lastAudits = snap.audits;
      AppendEvent("game_start", "");
      LOGI("Game started"s);
   }
}

// A game in progress when the emulation stops (table exited) is reported with what was last read
static void EndTracking()
{
   if (gamePhase == GamePhase::Playing)
      OnGameEnd(lastPlayerCount, lastScores, lastAudits, false);
   gamePhase = GamePhase::Unknown;
   confirmedGameOver.reset();
   candidateGameOver.reset();
   lastScores.clear();
   lastPlayerCount = 0;
   attractAudits.clear();
   gameStartAudits.clear();
   lastAudits.clear();
   warnedNoGameOver = false;
}

// Main thread, once per second while a game is watched
static void MSGPIAPI Poll(void*)
{
   pollQueued = false;
   if (unloading || !watching)
      return;
   if (std::optional<Snapshot> snap = Read(); snap)
   {
      UpdateGame(*snap); // First, so that a game's end is logged before the table changes it brought
      UpdateTables(*snap);
   }
   pollQueued = true;
   msgApi->RunOnMainThread(endpointId, 1., Poll, nullptr);
}

// Main thread, before the state sources change: stop reading them (nothing borrowed from them is kept between polls)
static void OnStateSourcesAboutToChange()
{
   if (watching)
      EndTracking();
   watching = false;
}

// Main thread, after the state sources changed: start watching a game that has a memory map
static void OnStateSourcesChanged()
{
   watching = false;
   highScores.Reset({});
   modeChampions.Reset({});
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
   std::optional<Snapshot> initial = Read();
   if (!initial)
      return; // States of a machine that is not running
   watching = true;
   EndTracking(); // Fresh game tracking state
   UpdateGame(*initial);
   highScores.Reset(std::move(initial->highScores));
   modeChampions.Reset(std::move(initial->modeChampions));
   if (!highScores.reported.empty())
      OnHighScores("start");
   if (!modeChampions.reported.empty())
      OnModeChampions("start");
   if (!pollQueued)
   {
      pollQueued = true;
      msgApi->RunOnMainThread(endpointId, 1., Poll, nullptr);
   }
}

}

using namespace GameEvent;

MSGPI_EXPORT void MSGPIAPI GameEventPluginLoad(const uint32_t sessionId, const MsgPluginAPI* api)
{
   msgApi = api;
   endpointId = sessionId;
   unloading = false;
   LPISetup(endpointId, msgApi);

   msgApi->RegisterSetting(endpointId, &outputFileProp);
   msgApi->RegisterSetting(endpointId, &eventFileProp);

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
      []() { OnStateSourcesAboutToChange(); },
      []() { OnStateSourcesChanged(); });
   controllers->Subscribe();
   stateSources->Subscribe();
}

MSGPI_EXPORT void MSGPIAPI GameEventPluginUnload()
{
   // Stop polling first: the flush below runs the pending poll, which then does not queue another one
   unloading = true;
   if (watching)
      EndTracking();
   watching = false;
   msgApi->FlushPendingCallbacks(endpointId);
   stateSources->Unsubscribe();
   controllers->Unsubscribe();
   stateSources = nullptr;
   controllers = nullptr;
   msgApi->ReleaseMsgID(readMemoryId);
   msgApi = nullptr;
}
