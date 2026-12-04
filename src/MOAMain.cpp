/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "ScriptMgr.h"
#include "Player.h"
#include "Config.h"
#include "Chat.h"
#include "Spell.h"
#include "ScriptedGossip.h"
#include "SpellMgr.h"
#include "ObjectMgr.h"
#include "ObjectAccessor.h"
#include "AsyncCallbackProcessor.h"
#include "StringFormat.h"
#include "SharedDefines.h"
#if __has_include("Playerbots.h")
#include "Playerbots.h"
#define MOA_HAS_PLAYERBOTS 1
#else
#define MOA_HAS_PLAYERBOTS 0
#endif
#include <unordered_map>
#include <vector>

struct MOA
{
    uint32 message;
    bool enable, enableCast, enableLearn;
    bool enableLearnOnLogin;
    bool enableAccountCache;
    bool skipBotsOnLogin;
    uint32 unlockSpell;   // AaH: 0 = off; a character knowing this spell gets account mounts from riding 75
};

MOA moa;

// Built once at startup: mount spell ID -> team_id (0=Alliance, 1=Horde, 2=neutral)
static std::unordered_map<uint32, uint32> s_mountTeamMap;
// Built once at startup: mount spell ID -> required riding skill rank (75, 150, 225, 300)
static std::unordered_map<uint32, uint32> s_mountSkillMap;
// Account-level cache of learned mounts: account_id -> (spell_id, team_id)
static std::unordered_map<uint32, std::vector<std::pair<uint32, uint32>>> s_accountMountCache;

// Class-specific mount spell ID -> required class
static const std::unordered_map<uint32, uint8> s_mountClassMap = {
    // Death Knight
    {48778, CLASS_DEATH_KNIGHT},
    {54729, CLASS_DEATH_KNIGHT},
    // Warlock
    {5784, CLASS_WARLOCK},
    {23161, CLASS_WARLOCK},
    // Paladin
    {34769, CLASS_PALADIN},
    {13819, CLASS_PALADIN},
    {23214, CLASS_PALADIN},
    {34767, CLASS_PALADIN}
};

// Class-specific mount spell ID -> required riding skill rank (not obtainable from items)
static const std::unordered_map<uint32, uint32> s_classMountSkillMap = {
    // Death Knight
    {48778, 75},
    {54729, 225},
    // Warlock
    {5784, 75},
    {23161, 150},
    // Paladin
    {34769, 75},
    {13819, 75},
    {23214, 150},
    {34767, 150}
};

// Class-specific mount spell ID -> required team/faction (not obtainable from items)
static const std::unordered_map<uint32, uint32> s_classMountTeamMap = {
    // Alliance Paladin
    {13819, TEAM_ALLIANCE},
    {23214, TEAM_ALLIANCE},
    // Horde Paladin
    {34769, TEAM_HORDE},
    {34767, TEAM_HORDE}
};

// Processes async login queries on every world tick
static QueryCallbackProcessor s_loginQueryProcessor;

static constexpr uint32 ALLIANCE_RACE_MASK      = 1101; // Human|Dwarf|NightElf|Gnome|Draenei
static constexpr uint32 HORDE_RACE_MASK         = 690;  // Orc|Undead|Tauren|Troll|BloodElf

// Riding Skill Spells
static constexpr uint32 SPELL_RIDING_APPRENTICE = 33388; // grants riding skill 75
static constexpr uint32 SPELL_RIDING_JOURNEYMAN = 33391; // grants riding skill 150
static constexpr uint32 SPELL_RIDING_EXPERT     = 34090; // grants riding skill 225
static constexpr uint32 SPELL_RIDING_ARTISAN    = 34091; // grants riding skill 300

// AaH (moa.unlock.spell): with the unlock spell, ground mounts (required riding 150 or less)
// from riding 75 and flying mounts (required riding 225/300) from riding 225.
static constexpr uint32 UNLOCK_MIN_RIDING       = 75;
static constexpr uint32 UNLOCK_MAX_GROUND_REQ   = 150;
static constexpr uint32 UNLOCK_MIN_FLYING       = 225;

class MOAPlayer : public PlayerScript
{
public:
    MOAPlayer() : PlayerScript("MOAPlayer") { }

    static bool IsPlayerBot(Player* player)
    {
#if MOA_HAS_PLAYERBOTS
        return sPlayerbotsMgr.GetPlayerbotAI(player) != nullptr;
#else
        (void)player;
        return false;
#endif
    }

    static bool IsRidingSkillSpell(uint32 spellID)
    {
        SpellLearnSkillNode const* learnSkill = sSpellMgr->GetSpellLearnSkill(spellID);
        return learnSkill && learnSkill->skill == SKILL_RIDING;
    }

    static uint16 RidingSkill(Player* player)
    {
        uint16 playerRidingSkill = player->GetSkillValue(SKILL_RIDING);

        if (player->HasSpell(SPELL_RIDING_ARTISAN))
            playerRidingSkill = std::max<uint16>(playerRidingSkill, 300);
        else if (player->HasSpell(SPELL_RIDING_EXPERT))
            playerRidingSkill = std::max<uint16>(playerRidingSkill, 225);
        else if (player->HasSpell(SPELL_RIDING_JOURNEYMAN))
            playerRidingSkill = std::max<uint16>(playerRidingSkill, 150);
        else if (player->HasSpell(SPELL_RIDING_APPRENTICE))
            playerRidingSkill = std::max<uint16>(playerRidingSkill, 75);
        return playerRidingSkill;
    }

    static bool HasUnlock(Player* player)
    {
        return moa.unlockSpell && player->HasSpell(moa.unlockSpell);
    }

    // Normal rule: riding skill >= the mount item's required rank. With the unlock spell
    // (AaH Paragon perk Adaptive Riding): see UNLOCK_* above.
    static bool CanLearnMount(uint16 ridingSkill, uint32 reqSkill, bool unlocked)
    {
        if (ridingSkill >= reqSkill)
            return true;
        if (!unlocked || ridingSkill < UNLOCK_MIN_RIDING)
            return false;
        return reqSkill <= UNLOCK_MAX_GROUND_REQ || ridingSkill >= UNLOCK_MIN_FLYING;
    }

    static uint32 RequiredSkill(uint32 spellID)
    {
        auto it = s_mountSkillMap.find(spellID);
        return it != s_mountSkillMap.end() ? it->second : 0;
    }

    static bool MountAllowed(Player* player, uint32 spellID, uint32 spellTeamId)
    {
        if (spellTeamId != uint32(player->GetTeamId()) && spellTeamId != 2)
            return false;
        auto classIt = s_mountClassMap.find(spellID);
        return classIt == s_mountClassMap.end() || player->getClass() == classIt->second;
    }

    static void ApplyMountsToPlayer(Player* player, std::vector<std::pair<uint32, uint32>> const& accountMounts)
    {
        uint16 const playerRidingSkill = RidingSkill(player);
        bool const unlocked = HasUnlock(player);

        uint8 playerClass = player->getClass();
        uint32 playerTeamId = player->GetTeamId();

        for (auto const& [spellID, spellTeamId] : accountMounts)
        {
            if (spellTeamId != playerTeamId && spellTeamId != 2)
                continue;

            auto classIt = s_mountClassMap.find(spellID);
            if (classIt != s_mountClassMap.end() && playerClass != classIt->second)
                continue;

            uint32 reqSkill = 0;
            auto it = s_mountSkillMap.find(spellID);
            if (it != s_mountSkillMap.end())
                reqSkill = it->second;

            if (CanLearnMount(playerRidingSkill, reqSkill, unlocked) && !player->HasSpell(spellID))
                player->learnSpell(spellID);
        }
    }

    // AaH: the Riding skill went up (any rank, trainer, .learn or .setskill): grant the account
    // mounts the new skill allows. Not while loading or logging out (SetSkill also runs then).
    void OnPlayerSetSkill(Player* player, uint32 skillId, uint32 value, uint32 /*max*/, uint32 /*step*/, uint32 newValue) override
    {
        if (skillId != SKILL_RIDING || newValue <= value)
            return;
        if (!player->IsInWorld() || !player->GetSession() || player->GetSession()->PlayerLogout())
            return;
        SyncAccountMounts(player);
    }

    // AaH: the unlock spell was removed (perk reset). Unlearn the account mounts this
    // character only had through the unlock; mounts its own riding skill allows stay.
    static void RemoveUnlockedMounts(Player* player, std::vector<std::pair<uint32, uint32>> const& accountMounts)
    {
        if (!player->IsInWorld() || !player->GetSession() || player->GetSession()->PlayerLogout() || HasUnlock(player))
            return;

        uint16 const playerRidingSkill = RidingSkill(player);
        uint32 removed = 0;
        for (auto const& [spellID, spellTeamId] : accountMounts)
        {
            if (!MountAllowed(player, spellID, spellTeamId) || !player->HasSpell(spellID))
                continue;
            if (CanLearnMount(playerRidingSkill, RequiredSkill(spellID), false))
                continue;
            player->RemoveAurasDueToSpell(spellID);   // dismount if riding it
            player->removeSpell(spellID, SPEC_MASK_ALL, false);
            ++removed;
        }
        if (removed)
            LOG_INFO("module", "MOA: unlock spell removed from {}: {} account mount(s) unlearned.", player->GetName(), removed);
    }

    using MountAction = void (*)(Player*, std::vector<std::pair<uint32, uint32>> const&);

    // Helper function to sync mounts from DB based on current skill
    void SyncAccountMounts(Player* player, MountAction action = &MOAPlayer::ApplyMountsToPlayer)
    {
        uint32 accountId = player->GetSession()->GetAccountId();

        if (moa.enableAccountCache)
        {
            auto cacheIt = s_accountMountCache.find(accountId);
            if (cacheIt != s_accountMountCache.end())
            {
                std::vector<std::pair<uint32, uint32>> const mounts = cacheIt->second;   // copy: learning a mount can add to the cache
                action(player, mounts);
                return;
            }
        }

        ObjectGuid guid = player->GetGUID();

        s_loginQueryProcessor.AddCallback(
            LoginDatabase.AsyncQuery(
                Acore::StringFormat("SELECT `spell_id`, `team_id` FROM `mod_mounts_on_account` WHERE `account_id`={};", accountId)
            ).WithCallback([guid, action](QueryResult result)
            {
                Player* p = ObjectAccessor::FindConnectedPlayer(guid);
                if (!p || !result)
                    return;

                std::vector<std::pair<uint32, uint32>> accountMounts;
                accountMounts.reserve(result->GetRowCount());

                do
                {
                    uint32 spellID = (*result)[0].Get<uint32>();
                    uint32 teamID = (*result)[1].Get<uint32>();
                    accountMounts.emplace_back(spellID, teamID);
                } while (result->NextRow());

                if (moa.enableAccountCache)
                {
                    uint32 accountId = p->GetSession()->GetAccountId();
                    s_accountMountCache[accountId] = accountMounts;
                }

                action(p, accountMounts);
            })
        );
    }

    void OnPlayerLogin(Player* player) override
    {
        if (moa.enable)
            ChatHandler(player->GetSession()).PSendSysMessage(moa.message);

        if (moa.skipBotsOnLogin && IsPlayerBot(player))
            return;

        if (moa.enableLearnOnLogin)
            SyncAccountMounts(player);
    }

    void CustomLearnSpell(Player* player, uint32 spellID)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellID);
        if (!spellInfo)
            return;

        bool isMountSpell = false;
        for (SpellEffectInfo const& effect : spellInfo->Effects)
        {
            if (effect.ApplyAuraName == SPELL_AURA_MOUNTED)
            {
                isMountSpell = true;
                break;
            }
        }

        if (!isMountSpell)
            return;

        uint32 teamId = 2;
        auto it = s_mountTeamMap.find(spellID);
        if (it != s_mountTeamMap.end())
            teamId = it->second;

        uint32 accountId = player->GetSession()->GetAccountId();

        LoginDatabase.Execute("INSERT IGNORE INTO `mod_mounts_on_account` (`account_id`, `team_id`, `spell_id`) VALUES ({}, {}, {});",
            accountId, teamId, spellID);

        if (moa.enableAccountCache)
        {
            auto cacheIt = s_accountMountCache.find(accountId);
            if (cacheIt != s_accountMountCache.end())
            {
                bool exists = false;
                for (auto const& [cachedSpellId, _] : cacheIt->second)
                {
                    if (cachedSpellId == spellID)
                    {
                        exists = true;
                        break;
                    }
                }

                if (!exists)
                    cacheIt->second.emplace_back(spellID, teamId);
            }
        }
    }

    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        uint32 const spellID = spell->GetSpellInfo()->Id;

        if (moa.enableCast)
            CustomLearnSpell(player, spellID);
    }

    void OnPlayerLearnSpell(Player* player, uint32 spellID) override
    {
        // 1. Check if the learned spell is a mount and save it to the DB
        if (moa.enableLearn)
            CustomLearnSpell(player, spellID);

        // 2. (AaH) Riding upgrades are handled in OnPlayerSetSkill below: riding ranks are a spell
        // chain, and the core doesn't call this hook when a higher rank supersedes a lower one
        // (Player::addSpell returns false), so only Apprentice ever arrived here.

        // 3. AaH: the unlock spell (moa.unlock.spell) was learned: grant the unlocked mounts.
        if (moa.unlockSpell && spellID == moa.unlockSpell)
            SyncAccountMounts(player);
    }

    // AaH: the unlock spell was removed (only ever by the module that teaches it, e.g. a
    // Paragon perk reset; a learned spell isn't touched by logout or aura clean-up).
    void OnPlayerForgotSpell(Player* player, uint32 spellID) override
    {
        if (!moa.unlockSpell || spellID != moa.unlockSpell)
            return;
        if (!player->IsInWorld() || !player->GetSession() || player->GetSession()->PlayerLogout())
            return;
        SyncAccountMounts(player, &MOAPlayer::RemoveUnlockedMounts);
    }
};

class MOAWorld : public WorldScript
{
public:
    MOAWorld() : WorldScript("MOAWorld") { }

    void OnStartup() override
    {
        ItemTemplateContainer const* items = sObjectMgr->GetItemTemplateStore();
        for (auto const& [entry, item] : *items)
        {
            // Spells[1].SpellId corresponds to spellid_2 in item_template:
            // the "on use" effect that teaches the mount riding spell.
            int32 spellId = item.Spells[1].SpellId;
            if (spellId <= 0)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo)
                continue;

            for (SpellEffectInfo const& effect : spellInfo->Effects)
            {
                if (effect.ApplyAuraName != SPELL_AURA_MOUNTED)
                    continue;

                uint32 teamId = 2;
                if (item.AllowableRace == ALLIANCE_RACE_MASK)
                    teamId = TEAM_ALLIANCE;
                else if (item.AllowableRace == HORDE_RACE_MASK)
                    teamId = TEAM_HORDE;

                s_mountTeamMap[spellId] = teamId;

                // Cache the required riding skill from the item template
                if (item.RequiredSkill == SKILL_RIDING)
                    s_mountSkillMap[spellId] = item.RequiredSkillRank;

                break;
            }
        }

        // Populate class-specific mounts that do not have associated items
        for (auto const& [spellId, skill] : s_classMountSkillMap)
            s_mountSkillMap[spellId] = skill;

        for (auto const& [spellId, teamId] : s_classMountTeamMap)
            s_mountTeamMap[spellId] = teamId;

        LOG_INFO("module", "MOA: Cached {} mount-to-faction mappings.", s_mountTeamMap.size());
    }

    void OnUpdate(uint32 /*diff*/) override
    {
        s_loginQueryProcessor.ProcessReadyCallbacks();
    }

    void OnBeforeConfigLoad(bool /*reload*/) override
    {
        sConfigMgr->LoadModulesConfigs();

        moa.enable = sConfigMgr->GetOption<bool>("moa.enable", true);
        moa.message = sConfigMgr->GetOption<uint32>("moa.message.id", 45000);
        moa.enableCast = sConfigMgr->GetOption<bool>("moa.enable.cast", false);
        moa.enableLearn = sConfigMgr->GetOption<bool>("moa.enable.learn", true);
        moa.enableLearnOnLogin = sConfigMgr->GetOption<bool>("moa.enable.learn.on.login", false);
        moa.enableAccountCache = sConfigMgr->GetOption<bool>("moa.enable.account.cache", true);
        moa.skipBotsOnLogin = sConfigMgr->GetOption<bool>("moa.skip.bots.on.login", true);
        moa.unlockSpell = sConfigMgr->GetOption<uint32>("moa.unlock.spell", 0);
    }
};

void AddMOAPlayerScripts()
{
    new MOAPlayer();
    new MOAWorld();
}

