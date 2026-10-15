#include "mod-ollama-chat_context.h"
#include "mod-ollama-chat_config.h"
#include "mod-ollama-chat_world.h"
#include "Bag.h"
#include "ChatHelper.h"
#include "DBCStores.h"
#include "Formulas.h"
#include "Group.h"
#include "Item.h"
#include "MapMgr.h"
#include "Pet.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotMgr.h"
#include "QuestDef.h"
#include "Random.h"
#include "SharedDefines.h"
#include "World.h"
#include "WorldSession.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>
#include <variant>
#include <vector>

namespace
{
    struct ContextLine
    {
        time_t      when;
        std::string who;    // speaker for channel lines, "where" for own lines
        std::string text;
    };

    // Lines kept per space and per bot. More than any prompt uses, so the
    // window setting decides what is shown rather than this cap.
    constexpr size_t kLinesKept = 12;

    std::mutex g_contextMutex;
    std::unordered_map<std::string, std::deque<ContextLine>> g_channelLines;
    std::unordered_map<uint64_t, std::deque<ContextLine>>    g_ownLines;

    void Push(std::deque<ContextLine>& lines, ContextLine line)
    {
        lines.push_back(std::move(line));
        while (lines.size() > kLinesKept)
            lines.pop_front();
    }

    std::string Ago(time_t now, time_t when)
    {
        const long minutes = static_cast<long>(now - when) / 60;
        if (minutes < 1)
            return "just now";
        return std::to_string(minutes) + (minutes == 1 ? " minute ago" : " minutes ago");
    }

    // The last `count` lines no older than the context window, oldest first.
    std::vector<ContextLine> Recent(const std::deque<ContextLine>& lines, uint32_t count, time_t now)
    {
        std::vector<ContextLine> out;
        for (auto it = lines.rbegin(); it != lines.rend() && out.size() < count; ++it)
        {
            if (g_ContextWindowSeconds > 0 && now - it->when > static_cast<time_t>(g_ContextWindowSeconds))
                break;
            out.push_back(*it);
        }
        std::reverse(out.begin(), out.end());
        return out;
    }

    std::string Lower(std::string text)
    {
        for (char& c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }

    // Whole-word (or whole-phrase) match, so "lf" does not match "half".
    bool ContainsPhrase(const std::string& hay, const std::string& phrase)
    {
        size_t pos = 0;
        while ((pos = hay.find(phrase, pos)) != std::string::npos)
        {
            const bool startOk = pos == 0 || !std::isalnum(static_cast<unsigned char>(hay[pos - 1]));
            const size_t end = pos + phrase.size();
            const bool endOk = end >= hay.size() || !std::isalnum(static_cast<unsigned char>(hay[end]));
            if (startOk && endOk)
                return true;
            pos = end;
        }
        return false;
    }

    void AppendList(std::string& list, const std::string& item)
    {
        if (!list.empty())
            list += ", ";
        list += item;
    }

    std::string QuestTitle(Player* bot, Quest const* quest)
    {
        std::string title = quest->GetTitle();
        if (auto const* locale = sObjectMgr->GetQuestLocale(quest->GetQuestId()))
        {
            int locIdx = bot->GetSession() ? bot->GetSession()->GetSessionDbLocaleIndex() : -1;
            if (locIdx >= 0)
                ObjectMgr::GetLocaleString(locale->Title, locIdx, title);
        }
        return title;
    }

    int32 QuestLevelFor(Player* bot, Quest const* quest)
    {
        int32 level = quest->GetQuestLevel();
        return level > 0 ? level : int32(bot->GetLevel());
    }

    bool IsGrey(Player* bot, Quest const* quest)
    {
        return QuestLevelFor(bot, quest) <= int32(Acore::XP::GetGrayLevel(bot->GetLevel()));
    }

    // "Gold Dust 4/10, Large Candle 6/8" for an unfinished quest.
    std::string QuestProgress(Quest const* quest, QuestStatusData const& status)
    {
        std::string progress;
        for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        {
            const int32 entry = quest->RequiredNpcOrGo[i];
            const uint32 need = quest->RequiredNpcOrGoCount[i];
            if (!entry || !need)
                continue;

            std::string name;
            if (entry > 0)
            {
                if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(uint32(entry)))
                    name = creature->Name;
            }
            else if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(uint32(-entry)))
                name = object->name;

            if (!name.empty())
                AppendList(progress, name + " " + std::to_string(std::min<uint32>(status.CreatureOrGOCount[i], need)) +
                                         "/" + std::to_string(need));
        }

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
        {
            const uint32 itemId = quest->RequiredItemId[i];
            const uint32 need = quest->RequiredItemCount[i];
            if (!itemId || !need)
                continue;

            if (ItemTemplate const* item = sObjectMgr->GetItemTemplate(itemId))
                AppendList(progress, item->Name1 + " " + std::to_string(std::min<uint32>(status.ItemCount[i], need)) +
                                         "/" + std::to_string(need));
        }
        return progress;
    }

    std::string ZoneName(int32 zoneOrSort)
    {
        if (zoneOrSort <= 0)
            return "";
        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(uint32(zoneOrSort)))
            return PlayerbotAI::GetLocalizedAreaName(area);
        return "";
    }
}

// --------------------------------------------------------------------------
// Line store

std::string OllamaContext_Key(ChatChannelSourceLocal source, const std::string& channelName,
                              uint32_t guildId, uint32_t groupLow, uint32_t zoneId, uint32_t teamId)
{
    switch (source)
    {
        case SRC_GUILD_LOCAL:
        case SRC_OFFICER_LOCAL:
            return guildId ? "guild:" + std::to_string(guildId) : std::string();
        case SRC_PARTY_LOCAL:
        case SRC_RAID_LOCAL:
            return groupLow ? "group:" + std::to_string(groupLow) : std::string();
        case SRC_GENERAL_LOCAL:
            return channelName.empty() ? std::string()
                                       : "channel:" + std::to_string(teamId) + ":" + channelName;
        case SRC_SAY_LOCAL:
        case SRC_YELL_LOCAL:
            return "say:" + std::to_string(zoneId);
        default:
            return "";
    }
}

std::string OllamaContext_Where(ChatChannelSourceLocal source, const std::string& channelName)
{
    switch (source)
    {
        case SRC_GUILD_LOCAL:
        case SRC_OFFICER_LOCAL:
            return "in guild chat";
        case SRC_PARTY_LOCAL:
        case SRC_RAID_LOCAL:
            return "in party chat";
        case SRC_GENERAL_LOCAL:
            return channelName.empty() ? "in a public channel" : "in " + channelName;
        case SRC_YELL_LOCAL:
            return "yelling";
        default:
            return "out loud";
    }
}

void OllamaContext_NoteChannelLine(const std::string& key, const std::string& speaker, const std::string& text)
{
    if (key.empty() || text.empty())
        return;
    std::lock_guard<std::mutex> lock(g_contextMutex);
    Push(g_channelLines[key], ContextLine{ time(nullptr), speaker, text });
}

void OllamaContext_NoteOwnLine(uint64_t botGuid, const std::string& where, const std::string& text)
{
    if (!botGuid || text.empty())
        return;
    std::lock_guard<std::mutex> lock(g_contextMutex);
    Push(g_ownLines[botGuid], ContextLine{ time(nullptr), where, text });
}

std::string OllamaContext_ChannelSection(const std::string& key)
{
    if (!g_ContextChannelLines || key.empty())
        return "";

    const time_t now = time(nullptr);
    std::vector<ContextLine> lines;
    {
        std::lock_guard<std::mutex> lock(g_contextMutex);
        auto it = g_channelLines.find(key);
        if (it == g_channelLines.end())
            return "";
        lines = Recent(it->second, g_ContextChannelLines, now);
    }
    if (lines.empty())
        return "";

    std::string out = "Recent messages in this chat, oldest first:\n";
    for (const ContextLine& line : lines)
        out += "- " + line.who + ": " + line.text + "\n";
    return out;
}

std::string OllamaContext_OwnSection(uint64_t botGuid)
{
    if (!g_ContextOwnLines || !botGuid)
        return "";

    const time_t now = time(nullptr);
    std::vector<ContextLine> lines;
    {
        std::lock_guard<std::mutex> lock(g_contextMutex);
        auto it = g_ownLines.find(botGuid);
        if (it == g_ownLines.end())
            return "";
        lines = Recent(it->second, g_ContextOwnLines, now);
    }
    if (lines.empty())
        return "";

    std::string out = "\nThings you said recently, oldest first:\n";
    for (const ContextLine& line : lines)
        out += "- (" + Ago(now, line.when) + ", " + line.who + ") " + line.text + "\n";
    return out;
}

// --------------------------------------------------------------------------
// Snapshot sections

std::string OllamaContext_Activity(Player* bot)
{
    if (!g_SnapshotIncludeActivity || !bot)
        return "";
    PlayerbotAI* botAI = PlayerbotsMgr::instance().GetPlayerbotAI(bot);
    if (!botAI)
        return "";

    std::string what;
    Player* master = botAI->GetMaster();
    if (bot->IsInCombat())
        what = "in the middle of a fight";
    else if (bot->IsInFlight())
        what = "on a flight";
    else if (master && master != bot && OllamaIsRealPlayer(master))
        what = "adventuring together with " + master->GetName();
    else
    {
        NewRpgInfo& info = botAI->rpgInfo;
        switch (info.GetStatus())
        {
            case RPG_DO_QUEST:
            {
                auto const* quest = std::get_if<NewRpgInfo::DoQuest>(&info.data);
                if (quest && quest->quest)
                    what = "working on the quest \"" + QuestTitle(bot, quest->quest) + "\"";
                else
                    what = "questing";
                break;
            }
            case RPG_GO_GRIND:
                what = "heading out to fight mobs for experience";
                break;
            case RPG_GO_CAMP:
                what = "heading back to the nearest town";
                break;
            case RPG_WANDER_RANDOM:
                what = "wandering around the area";
                break;
            case RPG_WANDER_NPC:
            {
                std::string name;
                if (auto const* wander = std::get_if<NewRpgInfo::WanderNpc>(&info.data))
                {
                    const ObjectGuid guid = wander->npcOrGo;
                    if (guid.IsCreature())
                    {
                        if (CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(guid.GetEntry()))
                            name = creature->Name;
                    }
                    else if (guid.IsGameObject())
                    {
                        if (GameObjectTemplate const* object = sObjectMgr->GetGameObjectTemplate(guid.GetEntry()))
                            name = object->name;
                    }
                }
                what = name.empty() ? "visiting the locals" : "on your way over to " + name;
                break;
            }
            case RPG_TRAVEL_FLIGHT:
                what = "on your way to the flight master";
                break;
            case RPG_REST:
                what = "taking a break";
                break;
            case RPG_OUTDOOR_PVP:
                what = "fighting over a world PvP objective";
                break;
            default:
                what = "not doing anything in particular";
                break;
        }
    }
    return "What you are doing right now: " + what + ".\n";
}

std::string OllamaContext_Quests(Player* bot)
{
    std::string out;
    if (!bot)
        return out;

    auto const& statusMap = bot->getQuestStatusMap();
    const int32 level = int32(bot->GetLevel());
    const int32 grey = int32(Acore::XP::GetGrayLevel(bot->GetLevel()));

    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        const uint32 questId = bot->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        const int32 questLevel = QuestLevelFor(bot, quest);
        const int32 diff = questLevel - level;
        const char* colour = diff >= 5    ? "red, far too hard"
                           : diff >= 3    ? "orange, hard"
                           : diff >= -2   ? "yellow"
                           : questLevel > grey ? "green, easy"
                                               : "grey, an old leftover";

        const std::string zone = ZoneName(quest->GetZoneOrSort());
        out += "- \"" + QuestTitle(bot, quest) + "\" (level " + std::to_string(questLevel) +
               (zone.empty() ? "" : ", " + zone) + ", " + colour + "): ";

        auto it = statusMap.find(questId);
        const QuestStatus status = it != statusMap.end() ? it->second.Status : QUEST_STATUS_NONE;
        switch (status)
        {
            case QUEST_STATUS_COMPLETE:   out += "done, ready to turn in"; break;
            case QUEST_STATUS_INCOMPLETE: out += "in progress"; break;
            case QUEST_STATUS_FAILED:     out += "failed"; break;
            default:                      out += "in your quest log"; break;
        }

        // The title alone left the model inventing what a quest asks for
        // ("mostly gathering herbs" for a fetch quest), so give it the
        // objective text and, while unfinished, the counts.
        if (status == QUEST_STATUS_INCOMPLETE || status == QUEST_STATUS_COMPLETE)
        {
            std::string objective = quest->GetObjectives();
            if (objective.size() > 160)
            {
                const size_t cut = objective.rfind(' ', 160);
                objective = objective.substr(0, cut == std::string::npos ? 160 : cut) + "...";
            }
            if (!objective.empty())
                out += ". Objective: " + objective;
        }
        if (status == QUEST_STATUS_INCOMPLETE && it != statusMap.end())
        {
            const std::string progress = QuestProgress(quest, it->second);
            if (!progress.empty())
                out += " Progress: " + progress + ".";
        }
        out += "\n";
    }
    return out;
}

std::string OllamaContext_Professions(Player* bot)
{
    if (!g_SnapshotIncludeProfessions || !bot)
        return "";

    static const uint32 primary[] = { SKILL_ALCHEMY, SKILL_BLACKSMITHING, SKILL_ENCHANTING, SKILL_ENGINEERING,
                                      SKILL_HERBALISM, SKILL_INSCRIPTION, SKILL_JEWELCRAFTING, SKILL_LEATHERWORKING,
                                      SKILL_MINING, SKILL_SKINNING, SKILL_TAILORING };
    static const uint32 secondary[] = { SKILL_COOKING, SKILL_FIRST_AID, SKILL_FISHING };

    auto list = [bot](auto const& skills)
    {
        std::string out;
        for (uint32 skill : skills)
        {
            if (!bot->HasSkill(skill))
                continue;
            SkillLineEntry const* entry = sSkillLineStore.LookupEntry(skill);
            if (!entry)
                continue;
            AppendList(out, std::string(entry->name[0]) + " " + std::to_string(bot->GetSkillValue(skill)) + "/" +
                                std::to_string(bot->GetMaxSkillValue(skill)));
        }
        return out;
    };

    const std::string main = list(primary);
    const std::string other = list(secondary);
    if (main.empty() && other.empty())
        return "";
    return "Professions: " + (main.empty() ? std::string("none") : main) +
           (other.empty() ? std::string() : ". Secondary skills: " + other) + ".\n";
}

std::string OllamaContext_Gear(Player* bot)
{
    if (!g_SnapshotIncludeGear || !bot)
        return "";

    static const char* const slotNames[EQUIPMENT_SLOT_END] = {
        "Head", "Neck", "Shoulders", "Shirt", "Chest", "Waist", "Legs", "Feet", "Wrists", "Hands",
        "Ring", "Ring", "Trinket", "Trinket", "Back", "Main hand", "Off hand", "Ranged", "Tabard" };

    std::string list;
    uint32 total = 0;
    uint32 counted = 0;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
            continue;   // cosmetic, and not worth the tokens
        Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item)
            continue;
        ItemTemplate const* proto = item->GetTemplate();
        if (!proto)
            continue;
        total += proto->ItemLevel;
        ++counted;
        AppendList(list, std::string(slotNames[slot]) + ": " + proto->Name1 + ", item level (ilvl) " +
                             std::to_string(proto->ItemLevel));
    }
    if (!counted)
        return "Your gear: nothing equipped.\n";
    // A bare "(19)" was not understood as an item level ("it's just a staff"),
    // so spell it out and say how to use it.
    return "Your equipped gear, average item level (ilvl) " + std::to_string(total / counted) + ": " + list +
           ". If someone asks about your gear, name the item and its item level (ilvl).\n";
}

std::string OllamaContext_Bags(Player* bot)
{
    if (!g_SnapshotIncludeBags || !bot)
        return "";

    std::map<uint32, uint32> counts;   // item entry -> count
    uint32 junk = 0;
    uint32 freeSlots = 0;

    auto visit = [&](Item* item)
    {
        if (!item)
        {
            ++freeSlots;
            return;
        }
        ItemTemplate const* proto = item->GetTemplate();
        if (!proto || proto->ItemId == 6948)   // the hearthstone says nothing
            return;
        if (proto->Quality == ITEM_QUALITY_POOR)
        {
            ++junk;
            return;
        }
        counts[proto->ItemId] += item->GetCount();
    };

    for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
        visit(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
    for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
        if (Bag* bag = bot->GetBagByPos(b))
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                visit(bag->GetItemByPos(uint8(j)));

    struct Entry
    {
        int         rank;
        std::string text;
    };
    std::vector<Entry> entries;
    for (auto const& [itemId, count] : counts)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto)
            continue;
        int rank = 4;
        std::string text = proto->Name1;
        switch (proto->Class)
        {
            case ITEM_CLASS_WEAPON:
            case ITEM_CLASS_ARMOR:
                rank = 0;
                text += " (item level (ilvl) " + std::to_string(proto->ItemLevel) + ")";
                break;
            case ITEM_CLASS_CONSUMABLE: rank = 1; break;
            case ITEM_CLASS_QUEST:      rank = 2; break;
            case ITEM_CLASS_TRADE_GOODS: rank = 3; break;
            default: break;
        }
        if (count > 1)
            text += " x" + std::to_string(count);
        entries.push_back({ rank, text });
    }
    std::stable_sort(entries.begin(), entries.end(), [](Entry const& a, Entry const& b) { return a.rank < b.rank; });

    std::string list;
    const size_t shown = std::min<size_t>(entries.size(), g_SnapshotMaxBagEntries);
    for (size_t i = 0; i < shown; ++i)
        AppendList(list, entries[i].text);
    if (entries.size() > shown)
        AppendList(list, std::to_string(entries.size() - shown) + " other things");
    if (junk)
        AppendList(list, std::to_string(junk) + " grey junk item" + (junk == 1 ? "" : "s"));

    return "In your bags: " + (list.empty() ? std::string("nothing") : list) +
           ". Free bag slots: " + std::to_string(freeSlots) + ".\n";
}

// --------------------------------------------------------------------------
// Place questions

namespace
{
    // The message names this place: the whole name, or one distinctive word of
    // it ("redridge" for Redridge Mountains, "stormwind" for Stormwind City).
    bool MentionsPlace(const std::string& lowerMessage, const std::string& placeName)
    {
        if (placeName.empty())
            return false;
        const std::string name = Lower(placeName);
        if (ContainsPhrase(lowerMessage, name))
            return true;

        static const char* const generic[] = { "forest", "mountains", "mountain", "city", "isle", "island", "woods",
                                               "hills", "highlands", "valley", "marsh", "peaks", "plains", "coast",
                                               "fields", "glade", "river", "shores", "sound", "basin", "gorge",
                                               "the", "keep", "camp", "village", "outpost", "lake" };
        size_t start = 0;
        while (start < name.size())
        {
            size_t end = start;
            while (end < name.size() && std::isalnum(static_cast<unsigned char>(name[end])))
                ++end;
            const std::string word = name.substr(start, end - start);
            bool isGeneric = false;
            for (const char* g : generic)
                if (word == g)
                    isGeneric = true;
            if (word.size() >= 5 && !isGeneric && ContainsPhrase(lowerMessage, word))
                return true;
            start = end + 1;
        }
        return false;
    }

    std::string AreaName(uint32 areaId)
    {
        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId))
            return PlayerbotAI::GetLocalizedAreaName(area);
        return "";
    }
}

int OllamaContext_PlaceRelevance(Player* bot, const std::string& message)
{
    if (!bot)
        return 0;
    const std::string lower = Lower(message);
    if (MentionsPlace(lower, AreaName(bot->GetZoneId())) || MentionsPlace(lower, AreaName(bot->GetAreaId())))
        return 2;

    auto const& statusMap = bot->getQuestStatusMap();
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        const uint32 questId = bot->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || IsGrey(bot, quest))
            continue;
        auto it = statusMap.find(questId);
        if (it == statusMap.end() || it->second.Status != QUEST_STATUS_INCOMPLETE)
            continue;
        if (MentionsPlace(lower, ZoneName(quest->GetZoneOrSort())))
            return 1;
    }
    return 0;
}

// --------------------------------------------------------------------------
// Chat links

std::string OllamaContext_LinkNames(Player* bot, const std::string& text)
{
    if (!g_LinkNamesInChat || !bot || text.empty() || text.find('|') != std::string::npos)
        return text;   // already has links or escapes: leave it alone

    // name -> link, for what the bot wears, carries and has in its quest log
    std::map<std::string, std::string> links;
    auto addItem = [&](Item* item)
    {
        if (!item)
            return;
        ItemTemplate const* proto = item->GetTemplate();
        if (proto && proto->Quality > ITEM_QUALITY_POOR && proto->Name1.size() >= 4)
            links.emplace(proto->Name1, ChatHelper::FormatItem(proto));
    };
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        addItem(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
    for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
        addItem(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
    for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
        if (Bag* bag = bot->GetBagByPos(b))
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                addItem(bag->GetItemByPos(uint8(j)));
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        if (uint32 questId = bot->GetQuestSlotQuestId(slot))
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
                if (quest->GetTitle().size() >= 4)
                    links.emplace(quest->GetTitle(), ChatHelper::FormatQuest(quest));
    if (links.empty())
        return text;

    // Longest names first, so "Large Candle" is not taken out of "Large Candle Holder".
    std::vector<std::pair<std::string, std::string>> byLength(links.begin(), links.end());
    std::stable_sort(byLength.begin(), byLength.end(),
                     [](auto const& a, auto const& b) { return a.first.size() > b.first.size(); });

    struct Span
    {
        size_t      start;
        size_t      length;
        std::string link;
    };
    std::vector<Span> spans;
    const std::string lower = Lower(text);
    for (auto const& [name, link] : byLength)
    {
        if (spans.size() >= 3)
            break;
        const std::string needle = Lower(name);
        size_t pos = 0;
        while ((pos = lower.find(needle, pos)) != std::string::npos)
        {
            size_t start = pos;
            size_t end = pos + needle.size();
            const bool startOk = start == 0 || !std::isalnum(static_cast<unsigned char>(lower[start - 1]));
            const bool endOk = end >= lower.size() || !std::isalnum(static_cast<unsigned char>(lower[end]));
            bool overlaps = false;
            for (Span const& span : spans)
                if (start < span.start + span.length && span.start < end)
                    overlaps = true;
            if (startOk && endOk && !overlaps)
            {
                // Swallow brackets the model wrote itself: "[Medicine Staff]".
                if (start > 0 && text[start - 1] == '[' && end < text.size() && text[end] == ']')
                {
                    --start;
                    ++end;
                }
                spans.push_back({ start, end - start, link });
                break;
            }
            pos = end;
        }
    }
    if (spans.empty())
        return text;

    std::sort(spans.begin(), spans.end(), [](Span const& a, Span const& b) { return a.start < b.start; });
    std::string out;
    size_t cursor = 0;
    for (Span const& span : spans)
    {
        out += text.substr(cursor, span.start - cursor);
        out += span.link;
        cursor = span.start + span.length;
    }
    out += text.substr(cursor);
    return out;
}

// --------------------------------------------------------------------------
// Group calls and help offers

bool OllamaContext_IsJoinOpportunity(const std::string& message)
{
    static const char* const phrases[] = {
        "anyone for", "anyone want", "anyone wanna", "anyone up for", "anyone keen", "anyone free",
        "anyone around", "anybody want", "anybody up for", "who wants", "whos up for", "who's up for",
        "lfg", "lfm", "lf1m", "lf2m", "lf3m", "lf4m", "lf", "looking for group", "looking for more",
        "need a group", "need group", "wanna group", "want to group", "group up", "party up", "join me",
        "any takers", "need help", "need a hand", "want help", "want a hand", "need any help", "can help",
        "help you", "help me", "help with", "come help",
        // asked of one bot or a few: "storio you wanna join us?"
        "join us", "wanna join", "want to join", "come join", "tag along", "come with us", "come with me",
        "quest with", "quest together", "group with", "wanna come", "want to come" };

    const std::string lower = Lower(message);
    for (const char* phrase : phrases)
        if (ContainsPhrase(lower, phrase))
            return true;
    return false;
}

namespace
{
    int BotRole(Player* bot)
    {
        if (PlayerbotAI::IsTank(bot))
            return ROLE_CALL_TANK;
        if (PlayerbotAI::IsHeal(bot))
            return ROLE_CALL_HEALER;
        return ROLE_CALL_DPS;
    }

    std::string RoleNoun(int role)
    {
        switch (role)
        {
            case ROLE_CALL_TANK:   return "tank";
            case ROLE_CALL_HEALER: return "healer";
            default:               return "damage dealer (DPS)";
        }
    }

    std::string RoleVerb(int role)
    {
        switch (role)
        {
            case ROLE_CALL_TANK:   return "tank";
            case ROLE_CALL_HEALER: return "heal";
            default:               return "do damage";
        }
    }

    std::string RolesNoun(int roles)
    {
        std::string out;
        for (int role : { ROLE_CALL_TANK, ROLE_CALL_HEALER, ROLE_CALL_DPS })
            if (roles & role)
                out += (out.empty() ? "" : " or ") + RoleNoun(role);
        return out;
    }
}

int OllamaContext_RequestedRoles(const std::string& message)
{
    const std::string lower = Lower(message);

    // "the tank died lol" and "what's your dps?" are not calls; "anyone tank?",
    // "lf healer" and "bob are you a tank?" are.
    static const char* const asks[] = {
        "anyone", "anybody", "any", "someone", "somebody", "who", "whos", "who's", "need", "needs",
        "lf", "lfg", "lfm", "lf1m", "lf2m", "lf3m", "lf4m", "looking for", "want", "wanna", "got a", "have a",
        "are you", "r u", "you a", "can you", "do you", "u a" };
    bool asking = false;
    for (const char* ask : asks)
        if (ContainsPhrase(lower, ask))
            asking = true;
    if (!asking)
        return 0;

    static const std::pair<const char*, int> words[] = {
        { "tank", ROLE_CALL_TANK }, { "tanks", ROLE_CALL_TANK }, { "tanking", ROLE_CALL_TANK },
        { "healer", ROLE_CALL_HEALER }, { "healers", ROLE_CALL_HEALER }, { "heals", ROLE_CALL_HEALER },
        { "healing", ROLE_CALL_HEALER }, { "you heal", ROLE_CALL_HEALER }, { "u heal", ROLE_CALL_HEALER }, { "healz", ROLE_CALL_HEALER },
        { "dps", ROLE_CALL_DPS }, { "deeps", ROLE_CALL_DPS }, { "damage dealer", ROLE_CALL_DPS } };
    int roles = 0;
    for (auto const& word : words)
        if (ContainsPhrase(lower, word.first))
            roles |= word.second;
    return roles;
}

bool OllamaContext_BotFillsRole(Player* bot, int roles)
{
    return bot && (BotRole(bot) & roles);
}

std::string OllamaContext_RoleFact(Player* bot)
{
    if (!bot)
        return "";
    return " In groups you play as a " + RoleNoun(BotRole(bot)) + ".";
}

std::string OllamaContext_JoinInstruction(Player* bot, Player* player, const std::string& message, bool& outYes,
                                          int roles)
{
    outYes = false;
    if (!g_GroupCallEnable || !bot || !player)
        return "";

    if (Group* group = bot->GetGroup())
    {
        if (group == player->GetGroup())
        {
            // "anyone a healer?" asked while this bot is already healing for them.
            if (roles && (BotRole(bot) & roles))
                return " You are already in " + player->GetName() + "'s group as their " + RoleNoun(BotRole(bot)) +
                       ", so say so briefly.";
            return "";
        }
        return " You are already in a group with other people, so you can't join " + player->GetName() +
               " right now.";
    }
    if (bot->GetTeamId() != player->GetTeamId())
        return "";
    // Playerbots refuses an invite from anyone more than this many levels
    // below the bot (GroupInvitationPermission = 1), so never promise it.
    if (int32(bot->GetLevel()) - int32(player->GetLevel()) > int32(g_GroupCallMaxLevelAbove))
        return "";
    if (bot->InBattleground() || bot->InBattlegroundQueue())
        return "";

    if (roles)
    {
        const int role = BotRole(bot);
        if (!(role & roles))
            return " " + player->GetName() + " is looking for a " + RolesNoun(roles) + ". You are not a " +
                   RolesNoun(roles) + ", so say so briefly.";
        // Too low to be any use in their dungeon, even though playerbots
        // would accept the invite.
        if (int32(player->GetLevel()) - int32(bot->GetLevel()) > int32(g_GroupCallMaxLevelAbove))
            return " " + player->GetName() + " is looking for a " + RolesNoun(roles) + ", but they are level " +
                   std::to_string(player->GetLevel()) + " and you are only level " + std::to_string(bot->GetLevel()) +
                   ", too low to keep up, so say so briefly.";
        outYes = true;
        return " " + player->GetName() + " is looking for a " + RolesNoun(roles) +
               ". Say yes in a few words, say you can " + RoleVerb(role) + ", and ask them to invite you.";
    }

    // A quest that fits what was asked, or where the player is, or where the
    // bot is. Named quests (by a word of the title in the message) win.
    const std::string lower = Lower(message);
    Quest const* best = nullptr;
    int bestScore = 0;
    auto const& statusMap = bot->getQuestStatusMap();
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        const uint32 questId = bot->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest || IsGrey(bot, quest))
            continue;
        auto it = statusMap.find(questId);
        if (it == statusMap.end() || it->second.Status != QUEST_STATUS_INCOMPLETE)
            continue;

        int score = 0;
        const std::string title = Lower(QuestTitle(bot, quest));
        size_t start = 0;
        while (start < title.size() && score < 3)
        {
            size_t end = start;
            while (end < title.size() && std::isalnum(static_cast<unsigned char>(title[end])))
                ++end;
            if (end - start >= 4 && ContainsPhrase(lower, title.substr(start, end - start)))
                score = 3;
            start = end + 1;
        }
        const int32 zone = quest->GetZoneOrSort();
        if (!score && zone > 0 && uint32(zone) == player->GetZoneId())
            score = 2;
        if (!score && zone > 0 && uint32(zone) == bot->GetZoneId())
            score = 1;
        if (score > bestScore)
        {
            bestScore = score;
            best = quest;
        }
    }

    const uint32 chance = best ? g_GroupCallYesChanceWithQuest : g_GroupCallYesChance;
    if (chance == 0 || urand(1, 100) > chance)
        return "";

    outYes = true;
    std::string out = " " + player->GetName() +
                      " is looking for company or offering help, and you want to team up with them. "
                      "Say yes in a few words and ask them to invite you";
    if (best)
    {
        std::string progress;
        auto it = statusMap.find(best->GetQuestId());
        if (it != statusMap.end())
            progress = QuestProgress(best, it->second);
        out += ", and mention you still need to finish \"" + QuestTitle(bot, best) + "\"" +
               (progress.empty() ? std::string() : " (" + progress + ")");
    }
    out += ".";
    return out;
}

// --------------------------------------------------------------------------
// The bot's own state

namespace
{
    struct EventLine
    {
        time_t      when;
        std::string text;
    };

    constexpr time_t kEventWindow = 30 * 60;
    constexpr size_t kEventsKept  = 6;

    std::mutex g_eventMutex;
    std::unordered_map<uint64_t, std::deque<EventLine>> g_events;

    uint32 Percent(uint32 cur, uint32 max)
    {
        return max ? static_cast<uint32>(uint64(cur) * 100 / max) : 0;
    }

    std::string ClockText()
    {
        const time_t now = time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char buf[8];
        std::strftime(buf, sizeof(buf), "%H:%M", &local);
        return buf;
    }

    // "north-east" from the bot to a point, using the map's axes (+x north, +y west).
    std::string Direction(Player* bot, float x, float y)
    {
        static const char* const names[] = { "north", "north-west", "west", "south-west",
                                              "south", "south-east", "east", "north-east" };
        float angle = std::atan2(y - bot->GetPositionY(), x - bot->GetPositionX());
        if (angle < 0)
            angle += 2 * float(M_PI);
        const int sector = int((angle + float(M_PI) / 8) / (float(M_PI) / 4)) % 8;
        return names[sector];
    }

    std::string PlaceName(uint32 mapId, float x, float y, float z)
    {
        uint32 zoneId = 0, areaId = 0;
        sMapMgr->GetZoneAndAreaId(PHASEMASK_NORMAL, zoneId, areaId, mapId, x, y, z);
        const std::string zone = ZoneName(int32(zoneId));
        const std::string area = areaId != zoneId ? ZoneName(int32(areaId)) : "";
        if (!area.empty() && !zone.empty())
            return area + " in " + zone;
        return zone.empty() ? area : zone;
    }

    // Where the bot's current playerbots plan is taking it.
    std::string Heading(Player* bot)
    {
        PlayerbotAI* botAI = PlayerbotsMgr::instance().GetPlayerbotAI(bot);
        if (!botAI || bot->IsInFlight())
            return "";

        NewRpgInfo& info = botAI->rpgInfo;
        WorldPosition const* pos = nullptr;
        if (auto const* grind = std::get_if<NewRpgInfo::GoGrind>(&info.data))
            pos = &grind->pos;
        else if (auto const* camp = std::get_if<NewRpgInfo::GoCamp>(&info.data))
            pos = &camp->pos;
        else if (auto const* quest = std::get_if<NewRpgInfo::DoQuest>(&info.data))
            pos = &quest->pos;
        else if (auto const* flight = std::get_if<NewRpgInfo::TravelFlight>(&info.data))
        {
            if (!flight->path.empty())
                if (TaxiNodesEntry const* node = sTaxiNodesStore.LookupEntry(flight->path.back()))
                    if (node->name[0] && *node->name[0])
                        return std::string("Where you are heading: taking a flight to ") + node->name[0] + ".\n";
            pos = &flight->flightMasterPos;
        }
        if (!pos || pos->GetMapId() != bot->GetMapId() || (pos->GetPositionX() == 0 && pos->GetPositionY() == 0))
            return "";

        const float yards = bot->GetDistance2d(pos->GetPositionX(), pos->GetPositionY());
        if (yards < 40)
            return "";
        const std::string place = PlaceName(pos->GetMapId(), pos->GetPositionX(), pos->GetPositionY(), pos->GetPositionZ());
        if (place.empty())
            return "";
        return "Where you are heading: " + place + ", about " + std::to_string(int(yards / 10 + 0.5f) * 10) +
               " yards " + Direction(bot, pos->GetPositionX(), pos->GetPositionY()) + ".\n";
    }

    std::string Experience(Player* bot)
    {
        if (bot->GetLevel() >= sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL))
            return "";
        const uint32 xp = bot->GetUInt32Value(PLAYER_XP);
        const uint32 next = bot->GetUInt32Value(PLAYER_NEXT_LEVEL_XP);
        if (!next)
            return "";
        std::string out = "Experience: " + std::to_string(Percent(xp, next)) + "% of the way to level " +
                          std::to_string(bot->GetLevel() + 1);
        if (bot->GetRestBonus() > 0)
            out += ", rested";
        return out + ".\n";
    }

    std::string Durability(Player* bot)
    {
        uint32 lowest = 100;
        bool broken = false;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item)
                continue;
            const uint32 max = item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
            if (!max)
                continue;
            const uint32 cur = item->GetUInt32Value(ITEM_FIELD_DURABILITY);
            broken = broken || cur == 0;
            lowest = std::min(lowest, Percent(cur, max));
        }
        if (broken)
            return "Gear condition: something you wear is broken; you need a repair.\n";
        if (lowest < 25)
            return "Gear condition: badly worn (" + std::to_string(lowest) + "%); you need a repair soon.\n";
        if (lowest < 60)
            return "Gear condition: worn (" + std::to_string(lowest) + "%).\n";
        return "";
    }

    std::string PetLine(Player* bot)
    {
        Pet* pet = bot->GetPet();
        if (!pet || !pet->IsAlive())
            return "";
        std::string family;
        if (CreatureTemplate const* info = pet->GetCreatureTemplate())
            if (CreatureFamilyEntry const* entry = sCreatureFamilyStore.LookupEntry(info->family))
                if (entry->Name[0] && *entry->Name[0])
                    family = entry->Name[0];
        std::string out = "Your pet: " + pet->GetName();
        if (!family.empty())
            out += " (" + family + ")";
        out += ", level " + std::to_string(pet->GetLevel()) + ", health " +
               std::to_string(Percent(pet->GetHealth(), pet->GetMaxHealth())) + "%";
        return out + ".\n";
    }

    // Facts about classic zones, so advice and directions come from here rather
    // than from the model's guesses. Dungeons only: raids are for level 60.
    struct ZoneFacts
    {
        const char* name;
        const char* facts;
    };

    const ZoneFacts kZones[] = {
        { "Elwynn Forest", "levels 1-10, Alliance. Towns: Northshire Abbey, Goldshire. Stormwind City is on its north-west edge" },
        { "Dun Morogh", "levels 1-10, Alliance. Towns: Coldridge Valley, Kharanos. Ironforge is here. Dungeon: Gnomeregan (levels 29-38), west of Kharanos" },
        { "Teldrassil", "levels 1-10, Alliance. Towns: Shadowglen, Dolanaar. Darnassus is on its west side; the boat to Auberdine leaves from Rut'theran Village" },
        { "Azuremyst Isle", "levels 1-10, Alliance. Towns: Ammen Vale, Azure Watch. The Exodar is on its west side" },
        { "Durotar", "levels 1-10, Horde. Towns: Valley of Trials, Razor Hill. Orgrimmar is in its north; dungeon Ragefire Chasm (levels 13-18) is inside Orgrimmar" },
        { "Mulgore", "levels 1-10, Horde. Towns: Camp Narache, Bloodhoof Village. Thunder Bluff is in its north" },
        { "Tirisfal Glades", "levels 1-10, Horde. Towns: Deathknell, Brill. The Undercity is in its east. Dungeon: Scarlet Monastery (levels 26-45), in the north-east" },
        { "Eversong Woods", "levels 1-10, Horde. Towns: Sunstrider Isle, Falconwing Square. Silvermoon City is in its north-east" },
        { "Westfall", "levels 10-20, Alliance. Town: Sentinel Hill. Dungeon: The Deadmines (levels 17-26), under Moonbrook in the south" },
        { "Loch Modan", "levels 10-20, Alliance. Town: Thelsamar" },
        { "Darkshore", "levels 10-20, Alliance. Town: Auberdine, with boats to Rut'theran Village and Menethil Harbor" },
        { "Bloodmyst Isle", "levels 10-20, Alliance. Town: Blood Watch" },
        { "The Barrens", "levels 10-25, Horde. Towns: The Crossroads, Camp Taurajo; Ratchet on the coast is neutral, with a boat to Booty Bay. Dungeons: Wailing Caverns (levels 17-24), Razorfen Kraul (levels 30-40), Razorfen Downs (levels 40-50)" },
        { "Silverpine Forest", "levels 10-20, Horde. Town: The Sepulcher. Dungeon: Shadowfang Keep (levels 22-30)" },
        { "Ghostlands", "levels 10-20, Horde. Town: Tranquillien" },
        { "Redridge Mountains", "levels 15-25, Alliance. Town: Lakeshire" },
        { "Stonetalon Mountains", "levels 15-27, contested. Towns: Stonetalon Peak (Alliance), Sun Rock Retreat (Horde)" },
        { "Duskwood", "levels 18-30, Alliance. Town: Darkshire" },
        { "Ashenvale", "levels 18-30, contested. Towns: Astranaar (Alliance), Splintertree Post (Horde). Dungeon: Blackfathom Deeps (levels 24-32), on the west coast" },
        { "Wetlands", "levels 20-30, Alliance. Town: Menethil Harbor, with boats to Auberdine and Theramore" },
        { "Hillsbrad Foothills", "levels 20-30, contested. Towns: Southshore (Alliance), Tarren Mill (Horde)" },
        { "Thousand Needles", "levels 25-35, contested. Town: Freewind Post (Horde)" },
        { "Alterac Mountains", "levels 30-40, contested. No towns" },
        { "Arathi Highlands", "levels 30-40, contested. Towns: Refuge Pointe (Alliance), Hammerfall (Horde)" },
        { "Desolace", "levels 30-40, contested. Towns: Nijel's Point (Alliance), Shadowprey Village (Horde). Dungeon: Maraudon (levels 46-55)" },
        { "Stranglethorn Vale", "levels 30-45, contested. Towns: Booty Bay (neutral, far south), Rebel Camp (Alliance), Grom'gol (Horde)" },
        { "Dustwallow Marsh", "levels 35-45, contested. Towns: Theramore Isle (Alliance), Brackenwall Village (Horde)" },
        { "Badlands", "levels 35-45, contested. Town: Kargath (Horde). Dungeon: Uldaman (levels 42-52)" },
        { "Swamp of Sorrows", "levels 35-45, contested. Town: Stonard (Horde). Dungeon: the Sunken Temple (levels 50-56)" },
        { "The Hinterlands", "levels 40-50, contested. Towns: Aerie Peak (Alliance), Revantusk Village (Horde)" },
        { "Feralas", "levels 40-50, contested. Towns: Feathermoon Stronghold (Alliance), Camp Mojache (Horde). Dungeon: Dire Maul (levels 55-60)" },
        { "Tanaris", "levels 40-50, contested. Town: Gadgetzan (neutral). Dungeon: Zul'Farrak (levels 44-54)" },
        { "Searing Gorge", "levels 43-50, contested. Town: Thorium Point. Blackrock Mountain is on its south edge: Blackrock Depths (levels 52-60), Blackrock Spire (levels 55-60)" },
        { "Azshara", "levels 45-55, contested. Towns: Talrendis Point (Alliance), Valormok (Horde)" },
        { "Blasted Lands", "levels 45-55, contested. Town: Nethergarde Keep (Alliance)" },
        { "Un'Goro Crater", "levels 48-55, contested. Town: Marshal's Refuge (neutral)" },
        { "Felwood", "levels 48-55, contested. Towns: Talonbranch Glade (Alliance), Bloodvenom Post (Horde)" },
        { "Burning Steppes", "levels 50-58, contested. Towns: Morgan's Vigil (Alliance), Flame Crest (Horde). Blackrock Mountain is on its north edge: Blackrock Depths (levels 52-60), Blackrock Spire (levels 55-60)" },
        { "Western Plaguelands", "levels 51-58, contested. Towns: Chillwind Camp (Alliance), The Bulwark (Horde). Dungeon: Scholomance (levels 58-60), on Caer Darrow" },
        { "Eastern Plaguelands", "levels 53-60, contested. Town: Light's Hope Chapel (neutral). Dungeon: Stratholme (levels 58-60)" },
        { "Winterspring", "levels 53-60, contested. Town: Everlook (neutral)" },
        { "Silithus", "levels 55-60, contested. Town: Cenarion Hold (neutral)" },
        { "Deadwind Pass", "levels 55-60, contested. No towns" },
        { "Moonglade", "a druid sanctuary. Town: Nighthaven" },
        { "Stormwind City", "the Alliance capital. Dungeon: the Stockade (levels 24-32)" },
        { "Ironforge", "a dwarf capital, Alliance" },
        { "Darnassus", "the night elf capital, Alliance" },
        { "The Exodar", "the draenei capital, Alliance" },
        { "Orgrimmar", "the Horde capital. Dungeon: Ragefire Chasm (levels 13-18)" },
        { "Thunder Bluff", "the tauren capital, Horde" },
        { "Undercity", "the Forsaken capital, Horde, under the ruins of Lordaeron" },
        { "Silvermoon City", "the blood elf capital, Horde" },
    };

    std::string ZoneLine(Player* bot)
    {
        AreaTableEntry const* area = sAreaTableStore.LookupEntry(bot->GetZoneId());
        if (!area || !area->area_name[0])
            return "";
        const std::string name = area->area_name[0];   // English names, as in the table
        for (ZoneFacts const& zone : kZones)
            if (name == zone.name)
                return "About " + name + ": " + zone.facts + ".\n";
        return "";
    }

    std::string RecentEvents(uint64_t guid)
    {
        std::lock_guard<std::mutex> lock(g_eventMutex);
        auto it = g_events.find(guid);
        if (it == g_events.end())
            return "";
        const time_t now = time(nullptr);
        std::string out;
        for (EventLine const& line : it->second)
            if (now - line.when <= kEventWindow)
                out += " - " + Ago(now, line.when) + ": " + line.text + "\n";
        return out.empty() ? "" : "What happened to you recently:\n" + out;
    }
}

void OllamaContext_NoteEvent(Player* player, const std::string& text)
{
    if (!g_SnapshotIncludeSelfState || !player || text.empty() || OllamaIsRealPlayer(player))
        return;
    std::lock_guard<std::mutex> lock(g_eventMutex);
    auto& lines = g_events[player->GetGUID().GetRawValue()];
    lines.push_back({ time(nullptr), text });
    while (lines.size() > kEventsKept)
        lines.pop_front();
}

std::string OllamaContext_Self(Player* bot)
{
    if (!g_SnapshotIncludeSelfState || !bot)
        return "";
    return "Local time: " + ClockText() + ".\n" + Heading(bot) + Experience(bot) + Durability(bot) + PetLine(bot) +
           ZoneLine(bot) + RecentEvents(bot->GetGUID().GetRawValue());
}

std::string OllamaContext_SharedQuests(Player* bot, Player* player)
{
    if (!g_SnapshotIncludeSelfState || !bot || !player || bot == player || !OllamaIsRealPlayer(player))
        return "";
    std::string shared;
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        const uint32 questId = bot->GetQuestSlotQuestId(slot);
        if (!questId || player->FindQuestSlot(questId) >= MAX_QUEST_LOG_SIZE)
            continue;
        if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
            AppendList(shared, "\"" + QuestTitle(bot, quest) + "\"");
    }
    return shared.empty() ? "" : " You and " + player->GetName() + " are both on " + shared + ".";
}
