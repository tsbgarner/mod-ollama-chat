#ifndef MOD_OLLAMA_CHAT_CONTEXT_H
#define MOD_OLLAMA_CHAT_CONTEXT_H

// What a bot knows about its surroundings beyond the message in front of it:
// recent lines in the chat it is speaking in, the lines it said itself, and
// facts about itself (activity, quests, professions, gear, bags). Plus the
// decision of whether a bot takes up a player's offer to group.
//
// Everything here reads Player state and must run on the world thread. The
// line store is mutex-guarded, so recording from delivery is safe.

#include "mod-ollama-chat_handler.h"
#include <cstdint>
#include <string>

class Player;

// Key for one conversation space (a channel instance, a guild, a group, or say
// range in a zone). Empty for whispers: private lines are not chat context.
std::string OllamaContext_Key(ChatChannelSourceLocal source, const std::string& channelName,
                              uint32_t guildId, uint32_t groupLow, uint32_t zoneId, uint32_t teamId);

// Human-readable "where", e.g. "in guild chat", for a bot's own-line memory.
std::string OllamaContext_Where(ChatChannelSourceLocal source, const std::string& channelName);

void OllamaContext_NoteChannelLine(const std::string& key, const std::string& speaker, const std::string& text);
void OllamaContext_NoteOwnLine(uint64_t botGuid, const std::string& where, const std::string& text);

// Prompt sections. Empty when there is nothing recent enough.
std::string OllamaContext_ChannelSection(const std::string& key);
std::string OllamaContext_OwnSection(uint64_t botGuid);

// Snapshot sections.
std::string OllamaContext_Activity(Player* bot);
std::string OllamaContext_Quests(Player* bot);
std::string OllamaContext_Professions(Player* bot);
std::string OllamaContext_Gear(Player* bot);
std::string OllamaContext_Bags(Player* bot);

// The bot's own state beyond the snapshot sections: the hour, where it is
// heading, XP to the next level, gear durability, its pet, facts about the zone
// it is in, and what happened to it in the last half hour.
std::string OllamaContext_Self(Player* bot);

// Quests the bot and the player both have open: "you're on Kobold Candles too?"
std::string OllamaContext_SharedQuests(Player* bot, Player* player);

// Things that happened to a bot, kept for half an hour: deaths, level-ups, good
// loot, finished quests, elite kills. Safe to call from any thread.
void OllamaContext_NoteEvent(Player* player, const std::string& text);

// A real player asking for company or offering help ("anyone for Hogger?").
bool OllamaContext_IsJoinOpportunity(const std::string& message);

// Roles a player asks for ("anyone tank?", "lf healer and dps"), as a mask of
// the ROLE_CALL_* bits; 0 when the message doesn't ask for a role.
enum : int { ROLE_CALL_TANK = 1, ROLE_CALL_HEALER = 2, ROLE_CALL_DPS = 4 };
int OllamaContext_RequestedRoles(const std::string& message);

// Whether the bot plays one of those roles, by playerbots' own tank and heal
// checks (the strategies it is running).
bool OllamaContext_BotFillsRole(Player* bot, int roles);

// The role the bot really plays, for any message that asks about roles
// ("bob are you a tank?"), so it doesn't guess from its spec name.
std::string OllamaContext_RoleFact(Player* bot);

// Turns the first mention of an item the bot wears or carries, or of a quest
// in its log, into a real chat link. Exact names only (case-insensitive,
// optionally in [brackets]); at most three links per line.
std::string OllamaContext_LinkNames(Player* bot, const std::string& text);

// How well a bot fits a question about a place ("anyone in darnassus?"):
// 2 = it is in the zone or area named, 1 = it has an unfinished quest there,
// 0 = no place in the message matches it.
int OllamaContext_PlaceRelevance(Player* bot, const std::string& message);

// Decides whether this bot says yes and returns the prompt instruction for it
// (empty when there is nothing to add). outYes is set when the bot accepts.
// With roles set (a role call), a bot that plays one of them says yes and
// says it can fill the role; any other bot says it doesn't play that role.
// The role itself comes from OllamaContext_RoleFact.
std::string OllamaContext_JoinInstruction(Player* bot, Player* player, const std::string& message, bool& outYes,
                                          int roles = 0);

#endif
