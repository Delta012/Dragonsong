#include "AttributesManagement.h"

#include "DetourUtil.h"

#include "MovementTypeReplacement.h"

#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

// Verbose stamina logging (per-setting / per-keyword resolution dump). Set to 0 to silence;
// the summary line and any NOT-FOUND errors are logged regardless of this flag.
#ifndef DRAGONSONG_STAMINA_DEBUG
#define DRAGONSONG_STAMINA_DEBUG 1
#endif

namespace
{
    constexpr std::uint32_t kSendActorValueUpdateId{ 38470 };

    // Param 3 is a float in xmm2, not a uint32 in r8: declaring it uint32 left xmm2 unset when
    // forwarding to the original, so the per-AV handler received garbage. Match the real ABI.
    using SendActorValueUpdateFn = void (*)(RE::Actor*, RE::ActorValue, float, float, std::uint64_t) noexcept;
    SendActorValueUpdateFn g_originalSendActorValueUpdate{ nullptr };

    float g_magickaRegenDelayMax{ 0.0f };
    // fStaminaRegenDelayMax lives in the settings block below (resolved by ResolveStaminaSettings),
    // but the SendActorValueUpdate hook above needs it, so declare it here instead.
    RE::Setting* g_regenDelayMax = nullptr;

    void SendActorValueUpdate_Hook(RE::Actor* a_actor, RE::ActorValue a_actorValue, float a_oldValue, float a_delta, std::uint64_t a_param5) noexcept
    {
        // Call the original first so our regen-delay writes land last and win.
        g_originalSendActorValueUpdate(a_actor, a_actorValue, a_oldValue, a_delta, a_param5);

        if (a_delta < 0.0f) {
            // AsActorValueOwner() uses the runtime-relocated AVO offset; a direct GetActorValue()
            // would bake in the compile-time offset (0xA8) and crash.
            if (a_actorValue == RE::ActorValue::kMagicka) {
                if (a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kMagicka) <= 0.0f) {
                    a_actor->UpdateRegenDelay(RE::ActorValue::kMagicka, g_magickaRegenDelayMax);

                    // This hook fires for every actor; the HUD meter is the player's, so guard to the player.
                    if (a_actor == RE::PlayerCharacter::GetSingleton()) {
                        RE::FlashHUDMeter(RE::ActorValue::kMagicka);
                    }
                }
            } else if (a_actorValue == RE::ActorValue::kStamina) {
                // CommonLib's UpdateRegenDelay writes unconditionally with no clamp, so this write
                // must replicate the vanilla max-guard: only raise the delay, never lower it, and
                // clamp to fStaminaRegenDelayMax.
                if (a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina) <= 0.0f) {
                    const float maxDelay = g_regenDelayMax ? g_regenDelayMax->GetFloat() : 0.0f;
                    const float current = a_actor->GetRegenDelay(RE::ActorValue::kStamina);
                    if (maxDelay > current) {
                        a_actor->UpdateRegenDelay(RE::ActorValue::kStamina, maxDelay);
                    }

                    if (a_actor == RE::PlayerCharacter::GetSingleton()) {
                        RE::FlashHUDMeter(RE::ActorValue::kStamina);
                    }
                }
            }
        }
    }

    enum class WeaponType : std::uint8_t
    {
        kUnarmed = 0,
        kDagger,
        kSword,
        kGreatsword,
        kBow,
        kCrossbow,
        kWarAxe,
        kMace,
        kSpear,
        kWarhammer,
        kBattleaxe,
        kLongspear,
        kKatana,
        kQuarterstaff,
        kStaff,
        kShield,
        kUnknown,
        kCount
    };

    constexpr std::size_t kWeaponTypeCount = static_cast<std::size_t>(WeaponType::kCount);

    // Checked in a fixed order purely as a deterministic tiebreak: each weapon carries exactly one
    // WeapType keyword, so ordering never changes the result in practice.
    struct KeywordEntry
    {
        const char* editorID;
        WeaponType  type;
    };
    constexpr KeywordEntry kWeaponKeywords[] = {
        { "WeapTypeSword",        WeaponType::kSword },
        { "WeapTypeWarAxe",       WeaponType::kWarAxe },
        { "WeapTypeDagger",       WeaponType::kDagger },
        { "WeapTypeMace",         WeaponType::kMace },
        { "WeapTypeBow",          WeaponType::kBow },
        { "WeapTypeStaff",        WeaponType::kStaff },
        { "WeapTypeWarhammer",    WeaponType::kWarhammer },
        { "WeapTypeGreatsword",   WeaponType::kGreatsword },
        { "WeapTypeBattleaxe",    WeaponType::kBattleaxe },
        { "WeapTypeKatana",       WeaponType::kKatana },
        { "WeapTypeSpear",        WeaponType::kSpear },
        { "WeapTypeLongspear",    WeaponType::kLongspear },
        { "WeapTypeQuarterstaff", WeaponType::kQuarterstaff },
        { "WeapTypeCrossbow",     WeaponType::kCrossbow },
    };

    // Per-weapon-type base cost setting names. nullptr = no base for that type (Unarmed is
    // attack-only, Shield is block/bash-only).
    struct BaseEntry
    {
        WeaponType  type;
        const char* attack;
        const char* block;
        const char* bash;
    };
    constexpr BaseEntry kBaseNames[] = {
        { WeaponType::kUnarmed,      "fStaminaAttackUnarmedBase",      nullptr,                        nullptr },
        { WeaponType::kDagger,       "fStaminaAttackDaggerBase",       "fStaminaBlockDaggerBase",       "fStaminaBashDaggerBase" },
        { WeaponType::kSword,        "fStaminaAttackSwordBase",        "fStaminaBlockSwordBase",        "fStaminaBashSwordBase" },
        { WeaponType::kGreatsword,   "fStaminaAttackGreatswordBase",   "fStaminaBlockGreatswordBase",   "fStaminaBashGreatswordBase" },
        { WeaponType::kBow,          "fStaminaAttackBowBase",          "fStaminaBlockBowBase",          "fStaminaBashBowBase" },
        { WeaponType::kCrossbow,     "fStaminaAttackCrossbowBase",     "fStaminaBlockCrossbowBase",     "fStaminaBashCrossbowBase" },
        { WeaponType::kWarAxe,       "fStaminaAttackWarAxeBase",       "fStaminaBlockWarAxeBase",       "fStaminaBashWarAxeBase" },
        { WeaponType::kMace,         "fStaminaAttackMaceBase",         "fStaminaBlockMaceBase",         "fStaminaBashMaceBase" },
        { WeaponType::kSpear,        "fStaminaAttackSpearBase",        "fStaminaBlockSpearBase",        "fStaminaBashSpearBase" },
        { WeaponType::kWarhammer,    "fStaminaAttackWarhammerBase",    "fStaminaBlockWarhammerBase",    "fStaminaBashWarhammerBase" },
        { WeaponType::kBattleaxe,    "fStaminaAttackBattleAxeBase",    "fStaminaBlockBattleAxeBase",    "fStaminaBashBattleAxeBase" },
        { WeaponType::kLongspear,    "fStaminaAttackLongspearBase",    "fStaminaBlockLongspearBase",    "fStaminaBashLongspearBase" },
        { WeaponType::kKatana,       "fStaminaAttackKatanaBase",       "fStaminaBlockKatanaBase",       "fStaminaBashKatanaBase" },
        { WeaponType::kQuarterstaff, "fStaminaAttackQuarterstaffBase", "fStaminaBlockQuarterstaffBase", "fStaminaBashQuarterstaffBase" },
        { WeaponType::kStaff,        "fStaminaAttackStaffBase",        "fStaminaBlockStaffBase",        "fStaminaBashStaffBase" },
        { WeaponType::kShield,       nullptr,                          "fStaminaBlockShieldBase",       "fStaminaBashShieldBase" },
    };

    // Resolved pointers, cached once at kDataLoaded. Values are NEVER baked in: every consumer
    // reads GetFloat() live so the user can retune the GMSTs in the CS without a rebuild.
    RE::BGSKeyword* g_keywords[std::size(kWeaponKeywords)] = {};
    RE::Setting*    g_attackBase[kWeaponTypeCount]         = {};
    RE::Setting*    g_blockBase[kWeaponTypeCount]          = {};
    RE::Setting*    g_bashBase[kWeaponTypeCount]           = {};
    RE::Setting*    g_blockDmgMult                         = nullptr;
    RE::Setting*    g_powerAttackMult                      = nullptr;
    RE::Setting*    g_powerBashMult                        = nullptr;
    RE::Setting*    g_drawBowBase                          = nullptr;
    RE::Setting*    g_aimCrossbowBase                      = nullptr;
    RE::Setting*    g_spellCastBase                        = nullptr;
    RE::Setting*    g_dualCastMult                         = nullptr;
    RE::Setting*    g_concSpellCastBase                    = nullptr;
    // Each is a per-second or one-shot base scaled at use time by GetEquipmentLoadMultiplier(actor).
    RE::Setting*    g_sprintBase                          = nullptr;
    RE::Setting*    g_sneakBase                           = nullptr;
    RE::Setting*    g_jumpBase                            = nullptr;
    RE::Setting*    g_swimBase                            = nullptr;
    // Previous frame's swim-drained state — detects the transition INTO the drained state so the
    // flash + message fires once, not every frame while drained. Player-only (BSTimerUpdate_Hook).
    bool g_prevSwimDrained{ false };
    RE::BGSKeyword* g_armorShield = nullptr;

    int g_staminaSettingsResolved = 0;
    int g_staminaSettingsTotal    = 0;
    int g_staminaKeywordsResolved = 0;

    // The string lives in the user's GMST sActionInsufficientStamina (Dragonsong.esp); it is inserted
    // into the GameSettingCollection by EnsureStaminaSettings() if absent, resolved by name here, and
    // read live via GetString() at use time so a `setgs` retune is picked up without a rebuild.
    RE::Setting* g_insufficientStaminaMsg = nullptr;

    // Vanilla HUD notification: a FREE function void ShowNotification(const char* msg, const char* a2,
    // bool a3). a2 is a UI menu/sound name ("UIMenuCancel" in the cast-failure callers) or null; a3 is
    // always true. Resolved once at install; called with the live GMST string.
    using ShowNotificationFn = void (*)(const char*, const char*, bool);
    ShowNotificationFn g_showNotification{ nullptr };

    // Call PlayerControls::sub with (gPlayerControls, 0x34, 2) — the EXACT call the R-key handler
    // (ReadyWeaponHandler::ProcessButton) tail-calls to lower a bow mid-draw (bow stays equipped,
    // hands lower, no shot). Null-guarded; a missing id only disables the interrupt.
    using PlayerControlsSubFn = std::uint64_t (*)(RE::PlayerControls*, int, int);
    PlayerControlsSubFn g_playerControlsSub{ nullptr };
    // Trampoline for the PlayerControls::sub detour (sneak re-entry deny). Set by InstallDetour;
    // g_playerControlsSub points at the detoured address, so existing callers (bow draw, force-
    // unsneak) route through PlayerControlsSub_Hook, whose gate allows them.
    PlayerControlsSubFn g_originalPlayerControlsSub{ nullptr };

    // Re-armed when the actor leaves the draw/aim family, so a re-draw at insufficient stamina is interrupted again.
    bool g_drawInterruptArmed{ true };

    // No-op if the setting or the function pointer is unresolved.
    void ShowInsufficientStaminaMessage()
    {
        if (g_showNotification && g_insufficientStaminaMsg) {
            g_showNotification(g_insufficientStaminaMsg->GetString(), nullptr, true);
        }
    }

    RE::Setting* ResolveStaminaSetting(RE::GameSettingCollection* a_collection, const char* a_name)
    {
        ++g_staminaSettingsTotal;
        RE::Setting* setting = a_collection ? a_collection->GetSetting(a_name) : nullptr;
        if (setting) {
            ++g_staminaSettingsResolved;
        } else {
            logger::error("Dragonsong stamina: GMST '{}' NOT FOUND — check Dragonsong.esp.", a_name);
        }
        return setting;
    }

    // The game registers a GMST in GameSettingCollection only when its own code references that
    // name, so the custom fStamina* settings in Dragonsong.esp are NOT present at runtime. Parse the
    // ESP and seed each Setting with its value, so the user's ESP edits take effect with no rebuild.
    // A GMST absent from the ESP is left absent (ResolveStaminaSetting logs NOT FOUND -> vanilla
    // fallback); for game-registered GMSTs the ESP value wins by overwriting the existing Setting.

    struct EspGmstValue
    {
        char kind{ 'n' };  // 'f' float, 'b' bool, 's' string, 'n' none
        float f{ 0.0f };
        int b{ 0 };
        std::string s;
    };

    bool IsRecordType(const std::uint8_t* a_record)
    {
        for (int i = 0; i < 4; ++i) {
            const std::uint8_t c = a_record[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
                return false;
            }
        }
        return true;
    }

    // Record header = 24 bytes, type tag FIRST: +0 type(4), +4 dataSize(u32), payload at +24.
    // Subrecord = tag(4) + size(u16) + payload. GMST payload = EDID(name) + DATA(value).
    //   DATA: float if size==4, bool if size==1, string otherwise (null-terminated).
    // GRUP walk: find "GRUP" tags; record-start found by scanning header sizes 16/20/24/28/32
    //   for a valid type tag + sane dataSize; records walked to the next GRUP boundary.
    void ParseEspGmsts(const std::vector<std::uint8_t>& a_data, std::unordered_map<std::string, EspGmstValue>& a_out)
    {
        const std::size_t n = a_data.size();

        auto readU32 = [&](std::size_t off) -> std::uint32_t {
            return static_cast<std::uint32_t>(a_data[off]) | (static_cast<std::uint32_t>(a_data[off + 1]) << 8) |
                   (static_cast<std::uint32_t>(a_data[off + 2]) << 16) | (static_cast<std::uint32_t>(a_data[off + 3]) << 24);
        };
        auto readU16 = [&](std::size_t off) -> std::uint16_t {
            return static_cast<std::uint16_t>(a_data[off] | (a_data[off + 1] << 8));
        };

        std::vector<std::size_t> grups;
        for (std::size_t i = 0; i + 4 <= n; ++i) {
            if (a_data[i] == 'G' && a_data[i + 1] == 'R' && a_data[i + 2] == 'U' && a_data[i + 3] == 'P') {
                grups.push_back(i);
                i += 3;
            }
        }

        for (std::size_t gi = 0; gi < grups.size(); ++gi) {
            const std::size_t g = grups[gi];
            const std::size_t gnext = (gi + 1 < grups.size()) ? grups[gi + 1] : n;

            bool haveRecStart = false;
            std::size_t recStart = 0;
            for (int hdr : { 16, 20, 24, 28, 32 }) {
                const std::size_t cand = g + hdr;
                if (cand + 24 <= gnext && IsRecordType(&a_data[cand])) {
                    const std::uint32_t ds = readU32(cand + 4);
                    if (ds > 0 && ds < 0x10000) {
                        recStart = cand;
                        haveRecStart = true;
                        break;
                    }
                }
            }
            if (!haveRecStart) {
                continue;
            }

            std::size_t i = recStart;
            while (i + 24 <= gnext) {
                if (!IsRecordType(&a_data[i])) {
                    break;
                }
                const std::uint32_t dsize = readU32(i + 4);
                const std::size_t payloadOff = i + 24;
                const std::size_t payloadEnd = payloadOff + dsize;
                if (payloadEnd > gnext || dsize == 0 || dsize > 0x100000) {
                    break;
                }

                std::string name;
                bool haveName = false;
                EspGmstValue val{};
                bool haveVal = false;

                std::size_t j = payloadOff;
                while (j + 6 <= payloadEnd) {
                    const std::uint16_t ssize = readU16(j + 4);
                    const std::size_t spay = j + 6;
                    const std::size_t spayEnd = spay + ssize;
                    if (spayEnd > payloadEnd) {
                        break;
                    }
                    if (std::memcmp(&a_data[j], "EDID", 4) == 0) {
                        std::size_t len = 0;
                        while (len < ssize && a_data[spay + len] != 0) {
                            ++len;
                        }
                        name.assign(reinterpret_cast<const char*>(&a_data[spay]), len);
                        haveName = true;
                    } else if (std::memcmp(&a_data[j], "DATA", 4) == 0) {
                        if (ssize == 4) {
                            float f;
                            std::memcpy(&f, &a_data[spay], 4);
                            val.kind = 'f';
                            val.f = f;
                            haveVal = true;
                        } else if (ssize == 1) {
                            val.kind = 'b';
                            val.b = a_data[spay];
                            haveVal = true;
                        } else {
                            std::size_t len = 0;
                            while (len < ssize && a_data[spay + len] != 0) {
                                ++len;
                            }
                            val.kind = 's';
                            val.s.assign(reinterpret_cast<const char*>(&a_data[spay]), len);
                            haveVal = true;
                        }
                    }
                    j = spayEnd;
                }

                if (std::memcmp(&a_data[i], "GMST", 4) == 0 && haveName) {
                    if (!haveVal) {
                        val.kind = 'n';
                    }
                    a_out[name] = val;
                }
                i = payloadEnd;
            }
        }
    }

    // Read a loaded plugin's raw bytes through the game's BSResource layer (MO2 VFS-aware), so the
    // virtual path resolves under Mod Organizer 2. Returns false (and logs) on any failure so the
    // caller can fall back to DLL-side defaults.
    bool ReadLoadedPluginBytes(const char* a_modName, std::vector<std::uint8_t>& a_out)
    {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            logger::error("Dragonsong stamina: TESDataHandler unavailable; cannot read {}.", a_modName);
            return false;
        }
        const RE::TESFile* file = dataHandler->LookupLoadedModByName(a_modName);
        if (!file) {
            logger::error("Dragonsong stamina: loaded plugin '{}' not found; cannot read its GMSTs.", a_modName);
            return false;
        }

        const std::uint32_t size = file->filesize;
        if (size == 0) {
            logger::error("Dragonsong stamina: '{}' reports filesize 0; cannot read its GMSTs.", a_modName);
            return false;
        }

        // Candidate paths, most-specific first. Under MO2 the game's BSResource layer resolves the
        // virtual path; try the TESFile's own path members, then the bare mod name.
        std::vector<std::string> candidates;
        if (file->path[0] != '\0') {
            candidates.emplace_back(file->path);
        }
        const std::string_view fileName = file->GetFilename();
        if (!fileName.empty()) {
            candidates.emplace_back(fileName);
        }
        candidates.emplace_back(a_modName);

        for (const auto& candidate : candidates) {
            RE::BSResourceNiBinaryStream stream(candidate);
            if (!stream.good()) {
                continue;
            }
            a_out.resize(size);
            if (stream.read(a_out.data(), size)) {
                logger::info("Dragonsong stamina: read {} ({} bytes) via '{}'.", a_modName, size, candidate);
                return true;
            }
            logger::warn("Dragonsong stamina: opened '{}' but read failed; trying next candidate.", candidate);
        }

        logger::error("Dragonsong stamina: failed to read {} through any candidate path; using DLL-side GMST defaults.", a_modName);
        return false;
    }

    bool LoadEspGmsts(std::unordered_map<std::string, EspGmstValue>& a_out)
    {
        std::vector<std::uint8_t> data;
        if (!ReadLoadedPluginBytes("Dragonsong.esp", data)) {
            return false;
        }
        ParseEspGmsts(data, a_out);
        logger::info("Dragonsong stamina: parsed {} GMST records from Dragonsong.esp.", a_out.size());
        return true;
    }

    void EnsureStaminaSettings()
    {
        RE::GameSettingCollection* collection = RE::GameSettingCollection::GetSingleton();
        if (!collection) {
            return;
        }

        std::unordered_map<std::string, EspGmstValue> espGmsts;
        LoadEspGmsts(espGmsts);

        auto seedFloat = [collection, &espGmsts](const char* a_name) {
            const auto it = espGmsts.find(a_name);
            if (it == espGmsts.end() || it->second.kind != 'f') {
                return;  // not in ESP -> leave missing; ResolveStaminaSetting logs NOT FOUND -> vanilla fallback
            }
            const float value = it->second.f;
            if (RE::Setting* existing = collection->GetSetting(a_name)) {
                existing->SetFloat(value);  // ESP wins even for a game-registered GMST
            } else {
                collection->InsertSetting(new RE::Setting(a_name, value));
            }
        };

        auto seedString = [collection, &espGmsts](const char* a_name) {
            const auto it = espGmsts.find(a_name);
            if (it == espGmsts.end() || it->second.kind != 's') {
                return;
            }
            if (RE::Setting* existing = collection->GetSetting(a_name)) {
                existing->SetString(it->second.s);
            } else {
                collection->InsertSetting(new RE::Setting(a_name, it->second.s));
            }
        };

        for (const auto& entry : kBaseNames) {
            if (entry.attack) {
                seedFloat(entry.attack);
            }
            if (entry.block) {
                seedFloat(entry.block);
            }
            if (entry.bash) {
                seedFloat(entry.bash);
            }
        }

        seedFloat("fStaminaBlockDmgMult");
        seedFloat("fStaminaPowerAttackMult");
        seedFloat("fStaminaPowerBashMult");
        seedFloat("fStaminaDrawBowBase");
        seedFloat("fStaminaAimCrossbowBase");
        seedFloat("fStaminaSpellCastBase");
        seedFloat("fStaminaDualCastMult");
        seedFloat("fStaminaConcSpellCastBase");
        seedFloat("fStaminaRegenDelayMax");
        seedFloat("fMagickaRegenDelayMax");
        seedFloat("fStaminaSprintBase");
        seedFloat("fStaminaSneakBase");
        seedFloat("fStaminaJumpBase");
        seedFloat("fStaminaSwimBase");

        // Vanilla sprint drain is REPLACED by fStaminaSprintBase x equipment-load multiplier, so zero
        // the three game-registered vanilla sprint GMSTs (not in the ESP) to make it contribute 0.
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaDrainMult") }) {
            s->SetFloat(0.0f);
        }
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaWeightBase") }) {
            s->SetFloat(0.0f);
        }
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaWeightMult") }) {
            s->SetFloat(0.0f);
        }

        seedString("sActionInsufficientStamina");
    }

    void ResolveStaminaSettings()
    {
        RE::GameSettingCollection* collection = RE::GameSettingCollection::GetSingleton();

        for (const auto& entry : kBaseNames) {
            const auto idx = static_cast<std::size_t>(entry.type);
            if (entry.attack) {
                g_attackBase[idx] = ResolveStaminaSetting(collection, entry.attack);
            }
            if (entry.block) {
                g_blockBase[idx] = ResolveStaminaSetting(collection, entry.block);
            }
            if (entry.bash) {
                g_bashBase[idx] = ResolveStaminaSetting(collection, entry.bash);
            }
        }

        g_blockDmgMult          = ResolveStaminaSetting(collection, "fStaminaBlockDmgMult");
        g_powerAttackMult       = ResolveStaminaSetting(collection, "fStaminaPowerAttackMult");
        g_powerBashMult         = ResolveStaminaSetting(collection, "fStaminaPowerBashMult");
        g_drawBowBase           = ResolveStaminaSetting(collection, "fStaminaDrawBowBase");
        g_aimCrossbowBase       = ResolveStaminaSetting(collection, "fStaminaAimCrossbowBase");
        g_spellCastBase         = ResolveStaminaSetting(collection, "fStaminaSpellCastBase");
        g_dualCastMult          = ResolveStaminaSetting(collection, "fStaminaDualCastMult");
        g_concSpellCastBase     = ResolveStaminaSetting(collection, "fStaminaConcSpellCastBase");
        g_regenDelayMax         = ResolveStaminaSetting(collection, "fStaminaRegenDelayMax");
        g_sprintBase          = ResolveStaminaSetting(collection, "fStaminaSprintBase");
        g_sneakBase           = ResolveStaminaSetting(collection, "fStaminaSneakBase");
        g_jumpBase            = ResolveStaminaSetting(collection, "fStaminaJumpBase");
        g_swimBase            = ResolveStaminaSetting(collection, "fStaminaSwimBase");
        // String GMST (not a float): resolved by name, read live via GetString() at use time.
        g_insufficientStaminaMsg = ResolveStaminaSetting(collection, "sActionInsufficientStamina");

        for (std::size_t i = 0; i < std::size(kWeaponKeywords); ++i) {
            auto* keyword = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(kWeaponKeywords[i].editorID);
            if (keyword) {
                g_keywords[i]      = keyword;
                ++g_staminaKeywordsResolved;
            } else {
                logger::error("Dragonsong stamina: keyword '{}' NOT FOUND — check Dragonsong.esp / vanilla plugins.", kWeaponKeywords[i].editorID);
            }
        }

        g_armorShield = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ArmorShield");
        if (!g_armorShield) {
            logger::error("Dragonsong stamina: keyword 'ArmorShield' NOT FOUND — shield bash will fall back to vanilla.");
        }

        logger::info("Dragonsong stamina: resolved {}/{} game settings, {}/{} WeapType keywords.",
            g_staminaSettingsResolved, g_staminaSettingsTotal, g_staminaKeywordsResolved, std::size(kWeaponKeywords));
    }

#if DRAGONSONG_STAMINA_DEBUG
    // Dump every resolved setting (with its live value) and keyword so the SKSE log can be
    // checked for completeness. Reads each cached pointer, which also keeps them referenced.
    void LogResolvedStaminaState()
    {
        auto logSetting = [](const char* a_name, RE::Setting* a_setting) {
            if (a_setting) {
                logger::info("Dragonsong stamina: {} = {}", a_name, a_setting->GetFloat());
            }
        };

        for (std::size_t i = 0; i < std::size(kWeaponKeywords); ++i) {
            if (g_keywords[i]) {
                logger::info("Dragonsong stamina: keyword '{}' resolved.", kWeaponKeywords[i].editorID);
            }
        }

        if (g_armorShield) {
            logger::info("Dragonsong stamina: keyword 'ArmorShield' resolved.");
        }

        for (const auto& entry : kBaseNames) {
            const auto idx = static_cast<std::size_t>(entry.type);
            if (entry.attack) {
                logSetting(entry.attack, g_attackBase[idx]);
            }
            if (entry.block) {
                logSetting(entry.block, g_blockBase[idx]);
            }
            if (entry.bash) {
                logSetting(entry.bash, g_bashBase[idx]);
            }
        }

        logSetting("fStaminaBlockDmgMult",          g_blockDmgMult);
        logSetting("fStaminaPowerAttackMult",       g_powerAttackMult);
        logSetting("fStaminaPowerBashMult",         g_powerBashMult);
        logSetting("fStaminaDrawBowBase",           g_drawBowBase);
        logSetting("fStaminaAimCrossbowBase",       g_aimCrossbowBase);
        logSetting("fStaminaSpellCastBase",         g_spellCastBase);
        logSetting("fStaminaDualCastMult",          g_dualCastMult);
        logSetting("fStaminaConcSpellCastBase",     g_concSpellCastBase);
        logSetting("fStaminaRegenDelayMax",         g_regenDelayMax);
        logSetting("fStaminaSprintBase",         g_sprintBase);
        logSetting("fStaminaSneakBase",          g_sneakBase);
        logSetting("fStaminaJumpBase",           g_jumpBase);
        logSetting("fStaminaSwimBase",           g_swimBase);

        // String GMST: logged with GetString() (NOT the float logSetting lambda above).
        if (g_insufficientStaminaMsg) {
            logger::info("Dragonsong stamina: sActionInsufficientStamina = '{}'", g_insufficientStaminaMsg->GetString());
        }
    }
#endif

    WeaponType GetWeaponType(const RE::TESObjectWEAP* a_weapon)
    {
        if (!a_weapon) {
            return WeaponType::kUnarmed;
        }
        for (std::size_t i = 0; i < std::size(kWeaponKeywords); ++i) {
            if (g_keywords[i] && a_weapon->HasKeyword(g_keywords[i])) {
                return kWeaponKeywords[i].type;
            }
        }
        return WeaponType::kUnknown;
    }

    // Recomputes the full worn/equipped weight by walking the actor's inventory and summing every
    // equipped item, and refreshes the ActorRuntimeData.equippedWeight cache as a side effect.
    // GetEquippedWeight() instead returns that cache whenever it is >= 0, and the game's incremental
    // cache update lags (observed: only the chest piece counted, gear swaps did not move the
    // multiplier), so we call CalcEquippedWeight() directly to force a fresh full recalculation. It
    // is private in CommonLibSSE, so it is reached through a function pointer resolved once at
    // install; the call site is null-guarded and falls back to GetEquippedWeight().
    using CalcEquippedWeightFn = float (*)(RE::Actor*);
    CalcEquippedWeightFn g_calcEquippedWeight{ nullptr };
    float GetEquipmentLoadMultiplier(RE::Actor* a_actor)
    {
        if (!a_actor) {
            return 1.0f;
        }
        auto* avo{ a_actor->AsActorValueOwner() };
        if (!avo) {
            return 1.0f;
        }
        const float maxCarry{ avo->GetActorValue(RE::ActorValue::kCarryWeight) };
        if (maxCarry <= 0.0f) {
            return 1.0f;
        }
        // Fresh recalc preferred; GetEquippedWeight() is a stale cache (see g_calcEquippedWeight).
        const float equipped{ g_calcEquippedWeight ? g_calcEquippedWeight(a_actor) : a_actor->GetEquippedWeight() };
        // Linear equip-load factor: 0.5x at 0% load rising to 2.0x at 100% load, clamped to [0, 1].
        const float ratio{ std::clamp(equipped / maxCarry, 0.0f, 1.0f) };
        return 0.5f + 1.5f * ratio;
    }

    float GetMovementStaminaCost(RE::Setting* a_base, RE::Actor* a_actor)
    {
        if (!a_base || !a_actor) {
            return 0.0f;
        }
        float baseValue{ a_base->GetFloat() };
        if (baseValue < 0.0f) {
            baseValue = 0.0f;
        }
        return baseValue * GetEquipmentLoadMultiplier(a_actor);
    }

    std::int32_t GetSkillLevel(RE::MagicItem* a_spell)
    {
        if (!a_spell || a_spell->effects.size() == 0) {
            return 0;
        }
        auto* effect{ a_spell->effects[0] };
        if (!effect || !effect->baseEffect) {
            return 0;
        }
        return effect->baseEffect->GetMinimumSkillLevel();
    }

    float ComputeSpellStaminaCost(RE::MagicItem* a_spell, bool a_dualCast, bool a_heldConcentration)
    {
        if (!a_spell) {
            return 0.0f;
        }
        RE::Setting* base{ a_heldConcentration ? g_concSpellCastBase : g_spellCastBase };
        if (!base) {
            return 0.0f;  // missing base setting -> no charge (neutral, no hard-coded literal)
        }
        float baseValue{ base->GetFloat() };
        if (baseValue < 0.0f) {
            baseValue = 0.0f;
        }
        const std::int32_t skillLevel{ GetSkillLevel(a_spell) };
        float cost{ baseValue * (1.0f + static_cast<float>(skillLevel) / 100.0f) };
        if (a_dualCast) {
            if (RE::Setting* dualMult{ g_dualCastMult }) {
                const float mult{ dualMult->GetFloat() };
                cost *= (mult < 0.0f) ? 0.0f : mult;  // missing mult -> x1.0; negative -> clamp 0
            }
        }
        return cost;
    }

    // The real cast-start entry point. The castdriver calls this for real cast attempts; the magic menu
    // never does (it queries castability through Actor::CheckCast). Denying here — by skipping the original
    // call — refuses the cast before SpellCast charges the one-shot stamina, and never fires for menu
    // queries (no grey-out) or mid-channel (the channel is maintained by Update, not RequestCastImpl).
    // The deny covers ALL casting types (incl. concentration, whose per-second channel drain lives in Update_Hook).
    using RequestCastImplFn = void (*)(RE::ActorMagicCaster*);
    RequestCastImplFn g_originalRequestCastImpl{ nullptr };

    void RequestCastImpl_Hook(RE::ActorMagicCaster* a_caster)
    {
        if (a_caster) {
            auto* spell{ a_caster->currentSpell };
            auto* actor{ a_caster->actor };
            if (spell && actor) {
                const bool dualCast{ a_caster->GetIsDualCasting() };
                const float cost{ ComputeSpellStaminaCost(spell, dualCast, false) * GetEquipmentLoadMultiplier(actor) };
                if (cost > 0.0f) {
                    if (auto* avo{ actor->AsActorValueOwner() }) {
                        const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
                        if (currentStamina < cost) {
                            if (actor == RE::PlayerCharacter::GetSingleton()) {
                                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                                ShowInsufficientStaminaMessage();
                            }
                            return;  // deny — skip the original, the cast never starts
                        }
                    }
                }
            }
        }
        g_originalRequestCastImpl(a_caster);
    }

    // The one-shot "used" charge. Charges the Single-Cast formula (heldConcentration=false: this is the
    // "used" moment, even for concentration spells) x the equipment-load multiplier, then tail-calls the
    // original. Charge routes through AsActorValueOwner() (runtime-relocated AVO offset), never a direct
    // Actor* ModActorValue — a compile-time offset crashes.
    using SpellCastFn = void (*)(RE::ActorMagicCaster*, bool, std::uint32_t, RE::MagicItem*);
    SpellCastFn g_originalSpellCast{ nullptr };

    void SpellCast_Hook(RE::ActorMagicCaster* a_caster, bool a_doCast, std::uint32_t a_arg2, RE::MagicItem* a_spell)
    {
        if (a_caster && a_doCast) {
            auto* spell{ a_spell ? a_spell : a_caster->currentSpell };
            auto* actor{ a_caster->actor };
            if (spell && actor) {
                const bool dualCast{ a_caster->GetIsDualCasting() };
                const float cost{ ComputeSpellStaminaCost(spell, dualCast, false) * GetEquipmentLoadMultiplier(actor) };
                if (cost > 0.0f) {
                    if (auto* avo{ actor->AsActorValueOwner() }) {
                        avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -cost);
                    }
                }
            }
        }
        g_originalSpellCast(a_caster, a_doCast, a_arg2, a_spell);
    }

    // Per-second held charge. Charges ONLY concentration spells while the caster is actively casting
    // them (held gate: state == kCasting && WhoIsCasting() != 0 && castingType == kConcentration), at
    // ConcFormula x equipment-load multiplier x deltaTime per frame. The state == kCasting gate suppresses
    // the drain during the charge-up/countdown phase; it runs only once the spell is fired and held.
    using UpdateFn = void (*)(RE::ActorMagicCaster*, float);
    UpdateFn g_originalUpdate{ nullptr };

    void Update_Hook(RE::ActorMagicCaster* a_caster, float a_delta)
    {
        if (a_caster) {
            auto* spell{ a_caster->currentSpell };
            auto* actor{ a_caster->actor };
            if (spell && actor && spell->GetCastingType() == RE::MagicSystem::CastingType::kConcentration
                && actor->WhoIsCasting() != 0
                && a_caster->state.underlying() == static_cast<std::uint32_t>(RE::MagicCaster::State::kCasting)) {
                const bool dualCast{ a_caster->GetIsDualCasting() };
                // Deny threshold is the PER-SECOND channel cost, not the per-frame slice: the per-frame
                // cost (~0.02) sits far below any realistic stamina floor, so a per-frame check never trips
                // before the channel is already dead. The channel stops once the caster cannot sustain one more second.
                const float perSecondCost{ ComputeSpellStaminaCost(spell, dualCast, true) * GetEquipmentLoadMultiplier(actor) };
                const float frameCost{ perSecondCost * a_delta };
                if (frameCost > 0.0f) {
                    if (auto* avo{ actor->AsActorValueOwner() }) {
                        const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
                        if (currentStamina < perSecondCost) {
                            // Deny continuing the channel: flash + message (player only), then interrupt
                            // the cast so the channeling stops; the original Update below sees the interrupted state.
                            if (actor == RE::PlayerCharacter::GetSingleton()) {
                                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                                ShowInsufficientStaminaMessage();
                            }
                            a_caster->InterruptCast(false);
                        } else {
                            avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -frameCost);
                        }
                    }
                }
            }
        }
        g_originalUpdate(a_caster, a_delta);
    }

    // Bridges the cost-calc hook (computes the attack cost and knows whether the actor can afford
    // it) and the attack-gate wrapper (decides allow/deny). The game calls the two at different
    // points; this carries the verdict between them. Single-threaded game code, so no sync needed.
    struct AttackGateSideChannel
    {
        bool deny = false;      // true when the last computed attack cost exceeds current stamina
        bool isPlayer = false;  // true when the attacking actor is the player (only the player flashes)
    };
    inline AttackGateSideChannel g_attackGate{};

    using CostCalcFn = float (*)(RE::ActorValueOwner*, RE::BGSAttackData*);
    CostCalcFn g_originalCostCalc{ nullptr };

    // Actor inherits ActorValueOwner at 0xB0 (SE) / 0xB8 (AE); the offset is runtime-versioned so
    // the same binary works on SE and AE — never hardcode it.
    RE::Actor* GetActorFromAVO(RE::ActorValueOwner* a_avo)
    {
        const auto offset = (REL::Module::get().version().compare(SKSE::RUNTIME_SSE_1_6_629)
                             == std::strong_ordering::less) ? 0xB0 : 0xB8;
        return reinterpret_cast<RE::Actor*>(reinterpret_cast<std::uintptr_t>(a_avo) - offset);
    }

    // Vanilla power-attack stamina obtains an opaque context pointer here, then feeds it to
    // BGSEntryPoint::HandleEntryPoint(kModPowerAttackStamina, ...) so entry-27 perks can mutate the
    // final cost. Null-guarded so a missing id only disables entry 27.
    using GetPowerAttackContextFn = void* (*)(RE::Actor*, std::int32_t);
    GetPowerAttackContextFn g_getPowerAttackContext{ nullptr };

    float StaminaCostCalc_Hook(RE::ActorValueOwner* a_avo, RE::BGSAttackData* a_attackData)
    {
        if (!a_attackData || !a_avo) {
            return g_originalCostCalc(a_avo, a_attackData);
        }

        auto* actor{ GetActorFromAVO(a_avo) };
        if (!actor) {
            return g_originalCostCalc(a_avo, a_attackData);
        }

        const bool isBash{ a_attackData->data.flags.all(RE::AttackData::AttackFlag::kBashAttack) };
        const bool isPower{ a_attackData->data.flags.all(RE::AttackData::AttackFlag::kPowerAttack) };

        if (isBash) {
            RE::Setting* base   = nullptr;
            float        weight = 0.0f;

            if (auto* offHand{ actor->GetEquippedObject(true) }; offHand && offHand->IsArmor()) {
                auto* armo{ static_cast<RE::TESObjectARMO*>(offHand) };
                if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                    base   = g_bashBase[static_cast<std::size_t>(WeaponType::kShield)];
                    weight = armo->weight;
                }
            }

            if (!base) {
                if (auto* mainHand{ actor->GetEquippedObject(false) }; mainHand && mainHand->IsWeapon()) {
                    auto* weap{ static_cast<RE::TESObjectWEAP*>(mainHand) };
                    const auto type{ GetWeaponType(weap) };
                    if (type != WeaponType::kUnarmed && type != WeaponType::kUnknown) {
                        base   = g_bashBase[static_cast<std::size_t>(type)];
                        weight = weap->weight;
                    }
                }
            }

            if (!base) {
                return g_originalCostCalc(a_avo, a_attackData);
            }

            // Known limitation: vanilla also folds perk entry points such as kModPowerAttackStamina into
            // the bash cost via a raw eval call with no clean CommonLibSSE wrapper. We deliberately do NOT
            // replicate them, so perk-based bash stamina modifiers are not applied here.
            // Settings are read live via GetFloat() so the user can retune the GMSTs without a rebuild.
            float bashBase{ base->GetFloat() };
            if (bashBase < 0.0f) {
                bashBase = 0.0f;
            }
            const float staminaMult{ a_attackData->data.staminaMult };  // game data, not clamped
            float cost{ (bashBase * staminaMult) * (1.0f + weight / 100.0f) };

            if (isPower) {
                if (!g_powerBashMult) {
                    return g_originalCostCalc(a_avo, a_attackData);  // missing setting -> vanilla
                }
                float powerMult{ g_powerBashMult->GetFloat() };
                if (powerMult < 0.0f) {
                    powerMult = 0.0f;
                }
                cost *= powerMult;
            }

            cost *= GetEquipmentLoadMultiplier(actor);

            const float currentStamina{ a_avo->GetActorValue(RE::ActorValue::kStamina) };
            g_attackGate.deny     = (currentStamina < cost);
            g_attackGate.isPlayer = (actor == RE::PlayerCharacter::GetSingleton());

            return cost;
        }

        // A dual-wield POWER attack averages both weapons; every other attack uses the attacking
        // hand's weapon. An empty attacking hand is unarmed even if the other hand holds a weapon.
        RE::TESObjectWEAP* leftWeap{ nullptr };
        RE::TESObjectWEAP* rightWeap{ nullptr };
        if (auto* offHand{ actor->GetEquippedObject(true) }; offHand && offHand->IsWeapon()) {
            leftWeap = static_cast<RE::TESObjectWEAP*>(offHand);
        }
        if (auto* mainHand{ actor->GetEquippedObject(false) }; mainHand && mainHand->IsWeapon()) {
            rightWeap = static_cast<RE::TESObjectWEAP*>(mainHand);
        }

        const bool dualWield{ leftWeap && rightWeap };

        float baseValue{ 0.0f };
        float weight{ 0.0f };

        if (isPower && dualWield) {
            const auto typeL{ GetWeaponType(leftWeap) };
            const auto typeR{ GetWeaponType(rightWeap) };
            RE::Setting* baseL{ g_attackBase[static_cast<std::size_t>(typeL)] };
            RE::Setting* baseR{ g_attackBase[static_cast<std::size_t>(typeR)] };
            if (!baseL || !baseR) {
                return g_originalCostCalc(a_avo, a_attackData);  // missing setting -> vanilla
            }
            float bl{ baseL->GetFloat() };
            float br{ baseR->GetFloat() };
            if (bl < 0.0f) {
                bl = 0.0f;
            }
            if (br < 0.0f) {
                br = 0.0f;
            }
            baseValue = (bl + br) / 2.0f;
            weight    = (leftWeap->weight + rightWeap->weight) / 2.0f;
        } else {
            // Hands are independent: an empty attacking hand is unarmed even if the other hand holds a weapon.
            const bool isLeft{ a_attackData->IsLeftAttack() };
            RE::TESObjectWEAP* weap{ nullptr };
            if (auto* hand{ actor->GetEquippedObject(isLeft) }; hand && hand->IsWeapon()) {
                weap = static_cast<RE::TESObjectWEAP*>(hand);
            }

            const auto type{ GetWeaponType(weap) };  // nullptr -> kUnarmed
            if (type == WeaponType::kUnknown) {
                return g_originalCostCalc(a_avo, a_attackData);  // unrecognized weapon -> vanilla
            }
            RE::Setting* base{ g_attackBase[static_cast<std::size_t>(type)] };
            if (!base) {
                return g_originalCostCalc(a_avo, a_attackData);  // missing setting -> vanilla
            }
            baseValue = base->GetFloat();
            if (baseValue < 0.0f) {
                baseValue = 0.0f;
            }
            weight = weap ? weap->weight : 0.0f;
        }

        const float staminaMult{ a_attackData->data.staminaMult };  // game data, not clamped
        float cost{ (baseValue * staminaMult) * (1.0f + weight / 100.0f) };

        if (isPower) {
            if (!g_powerAttackMult) {
                return g_originalCostCalc(a_avo, a_attackData);  // missing setting -> vanilla
            }
            float powerMult{ g_powerAttackMult->GetFloat() };
            if (powerMult < 0.0f) {
                powerMult = 0.0f;
            }
            cost *= powerMult;
        }

        cost *= GetEquipmentLoadMultiplier(actor);

        // Runs AFTER the power and equipment-load multipliers so entry-27 perks see the fully-computed cost (matches vanilla).
        if (isPower && g_getPowerAttackContext) {
            void* context{ g_getPowerAttackContext(actor, 0) };
            RE::BGSEntryPoint::HandleEntryPoint(
                RE::BGSEntryPoint::ENTRY_POINT::kModPowerAttackStamina, actor, context, &cost);
        }

        const float currentStamina{ a_avo->GetActorValue(RE::ActorValue::kStamina) };
        g_attackGate.deny     = (currentStamina < cost);
        g_attackGate.isPlayer = (actor == RE::PlayerCharacter::GetSingleton());

        return cost;
    }

    // Attack gate: decides whether an attack may be initiated. We WRAP rather than reimplement —
    // the refcounted attack-data lookup and type-tag extraction are unexposed in CommonLibSSE, and
    // reimplementing risks a crash/leak. The wrapper only tightens the allow->deny decision.
    using AttackGateFn = std::uint64_t (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);
    AttackGateFn g_originalGate{ nullptr };

    std::uint64_t AttackGate_Hook(std::uintptr_t p1, std::uintptr_t p2, std::uintptr_t p3, std::uintptr_t p4)
    {
        // Clear the side channel so a stale verdict from a previous attack cannot leak in. The
        // original gate calls the cost-calc hook, which sets deny/isPlayer for the attack.
        g_attackGate.deny = false;

        const auto result{ g_originalGate(p1, p2, p3, p4) };

        // The original allowed the attack but our stricter stamina check says it cannot be afforded:
        // override to deny. (result & 0xFF) masks the 0/1 decision, correct whether the true return
        // type is bool, int, or uint64_t (the low byte always holds the decision).
        if ((result & 0xFF) != 0 && g_attackGate.deny) {
            if (g_attackGate.isPlayer) {
                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                // Mirror vanilla's "You don't have enough Magicka" HUD notification with the user's
                // sActionInsufficientStamina GMST string, read live.
                ShowInsufficientStaminaMessage();
            }
            // Mirror the vanilla deny-field write.
            *reinterpret_cast<std::int32_t*>(p2 + 0x38) = -1;
            return 0;
        }

        // The vanilla gate already denied the swing but our side channel says the attack cannot be
        // afforded. Vanilla already flashed the meter on its own deny, so only add the message here —
        // no second flash, no deny-field rewrite.
        if ((result & 0xFF) == 0 && g_attackGate.deny && g_attackGate.isPlayer) {
            ShowInsufficientStaminaMessage();
        }

        return result;
    }

    // Actor::SetSneaking and Actor::Jump are not declared in CommonLibSSE, so they use manual
    // signatures. Jump's signature is a best guess: on x64 an extra/ignored argument is harmless,
    // but a wrong signature crashes on call.
    using SetSneakingFn = void (*)(RE::Actor*, bool);
    SetSneakingFn g_originalSetSneaking{ nullptr };

    // Force-unsneak: resets the movement input state. Part of the vanilla force-exit sequence
    // replicated when stamina runs out mid-sneak.
    using MovementInputResetFn = void (*)(RE::Actor*);
    MovementInputResetFn g_movementInputReset{ nullptr };

    using JumpFn = bool (*)(RE::Actor*, bool);
    JumpFn g_originalJump{ nullptr };

    void SetSneaking_Hook(RE::Actor* a_actor, bool a_sneak)
    {
        // Deny STARTING to sneak for the player when stamina cannot sustain it; stopping is always
        // allowed. The force-unsneak from the drain logic calls g_originalSetSneaking directly,
        // bypassing this hook.
        auto* player{ RE::PlayerCharacter::GetSingleton() };
        if (a_actor == player && a_sneak) {
            const float cost{ GetMovementStaminaCost(g_sneakBase, a_actor) };
            if (auto* avo{ a_actor->AsActorValueOwner() }) {
                const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
                if (currentStamina < cost) {
                    RE::FlashHUDMeter(RE::ActorValue::kStamina);
                    ShowInsufficientStaminaMessage();
                    return;
                }
            }
        }
        g_originalSetSneaking(a_actor, a_sneak);
    }

    bool Jump_Hook(RE::Actor* a_actor, bool a_param2)
    {
        // One-shot jump stamina cost: deny when stamina cannot afford it, else charge after the jump succeeds.
        auto* player{ RE::PlayerCharacter::GetSingleton() };
        if (a_actor != player) {
            return g_originalJump(a_actor, a_param2);
        }
        const float cost{ GetMovementStaminaCost(g_jumpBase, a_actor) };
        if (auto* avo{ a_actor->AsActorValueOwner() }) {
            const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
            if (currentStamina < cost) {
                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                ShowInsufficientStaminaMessage();
                return false;
            }
            const bool result{ g_originalJump(a_actor, a_param2) };
            if (cost > 0.0f && cost <= currentStamina) {
                avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -cost);
            }
            return result;
        }
        return g_originalJump(a_actor, a_param2);
    }

    // Voluntary sneak entry asserts the crouch posture via PlayerControls::sub(controls, 0x3b, 2)
    // BEFORE SetSneaking sets the movement flag, so the SetSneaking deny alone leaves a "zombie
    // sneak" (crouched + sneak-walking, IsSneaking()==false, no drain). This detour blocks that lever.
    std::uint64_t PlayerControlsSub_Hook(RE::PlayerControls* a_controls, int a_actionID, int a_value)
    {
        if (a_actionID == 0x3b && a_value == 2) {
            if (auto* player{ RE::PlayerCharacter::GetSingleton() }) {
                if (auto* state{ player->AsActorState() }) {
                    if (!state->IsSneaking()) {
                        const float cost{ GetMovementStaminaCost(g_sneakBase, player) };
                        if (auto* avo{ player->AsActorValueOwner() }) {
                            const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
                            if (currentStamina < cost) {
                                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                                ShowInsufficientStaminaMessage();
                                return 0;
                            }
                        }
                    }
                }
            }
        }
        return g_originalPlayerControlsSub(a_controls, a_actionID, a_value);
    }

    // Shot cost = fStaminaAttack{Bow,Crossbow}Base x (1 + weaponWeight/100) x equipment-load
    // multiplier. Single source of truth for the draw-interrupt deny threshold and the release
    // one-shot charge, so the formula cannot drift. Missing base -> 0 (free shot).
    float GetShotCost(RE::TESObjectWEAP* a_weap, RE::Actor* a_player, WeaponType a_type)
    {
        RE::Setting* shotBase{ g_attackBase[static_cast<std::size_t>(a_type)] };
        if (!shotBase) {
            return 0.0f;
        }
        float shotCost{ shotBase->GetFloat() };
        if (shotCost < 0.0f) {
            shotCost = 0.0f;
        }
        shotCost *= (1.0f + a_weap->weight / 100.0f);
        shotCost *= GetEquipmentLoadMultiplier(a_player);
        return shotCost;
    }

    using BSTimerUpdateFn = void (*)(RE::BSTimer*, std::int32_t);
    BSTimerUpdateFn g_originalBSTimerUpdate{ nullptr };

    // Previous frame's attack state — detects the drawn/aiming -> release transition that charges the one-shot shot cost.
    RE::ATTACK_STATE_ENUM g_prevAttackState{ RE::ATTACK_STATE_ENUM::kNone };

    void BSTimerUpdate_Hook(RE::BSTimer* a_timer, std::int32_t a_currentTicks)
    {
        // Call the original first so delta/pauseCount reflect this frame's tick.
        g_originalBSTimerUpdate(a_timer, a_currentTicks);

        if (a_timer->pauseCount != 0) {
            return;
        }

        auto* player{ RE::PlayerCharacter::GetSingleton() };
        if (!player) {
            return;
        }
        auto* state{ player->AsActorState() };
        if (!state) {
            return;
        }

        // "Drained" = swimming with insufficient stamina. The flash + message fire only once on the
        // transition into the drained state.
        bool swimDrained{ false };
        if (state->IsSwimming()) {
            const float swimRate{ GetMovementStaminaCost(g_swimBase, player) };
            if (auto* swimAvo{ player->AsActorValueOwner() }) {
                const float currentStamina{ swimAvo->GetActorValue(RE::ActorValue::kStamina) };
                swimDrained = currentStamina < swimRate;
            }
            if (swimDrained && !g_prevSwimDrained) {
                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                ShowInsufficientStaminaMessage();
            }
            SetActorSwimDrained(player, swimDrained);
        } else {
            SetActorSwimDrained(player, false);
        }
        g_prevSwimDrained = swimDrained;

        // Suppress stamina regen while power attacking / blocking / charging a spell / sneaking /
        // swimming. Re-raise the per-AV regen delay every frame; only raise, never lower, so the
        // larger depletion delay survives. 0.1 must exceed the largest frame delta so the countdown
        // never hits 0 (safe to ~10 fps).
        {
            constexpr float kRegenBlockDelay{ 0.1f };
            if (player->IsPowerAttacking() || player->IsBlocking() || player->WhoIsCasting() != 0
                || state->IsSneaking() || state->IsSwimming()) {
                const float currentDelay{ player->GetRegenDelay(RE::ActorValue::kStamina) };
                if (kRegenBlockDelay > currentDelay) {
                    player->UpdateRegenDelay(RE::ActorValue::kStamina, kRegenBlockDelay);
                }
            }
        }

        // Skipped while paused: the actor-state bits and velocity are stale then, so draining would
        // burn stamina for no reason. UI::GameIsPaused catches most menus (pauseCount does not);
        // IsShowingMenus is deliberately avoided — its menuSystemVisible flag reads true in normal play.
        auto* ui{ RE::UI::GetSingleton() };
        const bool menuActive{ ui && ui->GameIsPaused() };
        if (!menuActive) {
            if (auto* moveAvo{ player->AsActorValueOwner() }) {
                const auto drainStamina{ [&](float a_rate) {
                    // Clamp the frame delta so a hitching frame (e.g. the first frame after a menu
                    // open/close) cannot spike the drain. Under-draining during a hitch is fine.
                    const float delta{ std::clamp(a_timer->delta, 0.0f, 0.1f) };
                    float drain{ a_rate * delta };
                    if (drain <= 0.0f) {
                        return;
                    }
                    const float currentStamina{ moveAvo->GetActorValue(RE::ActorValue::kStamina) };
                    if (drain > currentStamina) {
                        drain = currentStamina;
                    }
                    if (drain > 0.0f) {
                        moveAvo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -drain);
                    }
                } };
                // Actor::IsMoving() reads the NPC AI movementController, which is null for the player,
                // so use the character controller's linear velocity instead. The epsilon filters idle
                // jitter; walking is ~80 u/s and sneaking ~40 u/s, so 5.0 separates moving from still.
                constexpr float kMoveEpsilon{ 5.0f };
                RE::NiPoint3 moveVel;
                player->GetLinearVelocity(moveVel);
                const bool isMoving{ moveVel.Length() > kMoveEpsilon };
                // Player movement input (WASD/stick); zero when no movement key is held. The swim drain must
                // require this: IsSwimming() is a passive state, so water drift / treading-water bobbing produce
                // velocity without input and would otherwise burn stamina. Sprint/sneak are gated on their own
                // state bits (IsSprinting/IsSneaking), which require input activation, so they need no input check.
                constexpr float kMoveInputEpsilon{ 0.1f };
                auto* pc{ RE::PlayerControls::GetSingleton() };
                const bool hasMoveInput{ pc && pc->data.moveInputVec.Length() > kMoveInputEpsilon };
                // Sprint: replaces the vanilla sprint drain (vanilla sprint GMSTs zeroed at install).
                if (state->IsSprinting() && isMoving) {
                    drainStamina(GetMovementStaminaCost(g_sprintBase, player));
                }
                // Sneak: drain while sneak-moving; when stamina drops below the per-second cost the
                // actor is forced out of the sneak state so it cannot sneak-walk on insufficient stamina.
                if (state->IsSneaking()) {
                    const float sneakCost{ GetMovementStaminaCost(g_sneakBase, player) };
                    if (isMoving) {
                        drainStamina(sneakCost);
                    }
                    if (moveAvo->GetActorValue(RE::ActorValue::kStamina) < sneakCost && g_originalSetSneaking) {
                        // Replicate the vanilla force-exit: release the sneak action through PlayerControls,
                        // clear the sneak state, reset movement input. This releases the crouch posture and
                        // stealth HUD while the actor keeps moving.
                        if (g_playerControlsSub) {
                            g_playerControlsSub(RE::PlayerControls::GetSingleton(), 0x3b, 2);
                        }
                        g_originalSetSneaking(player, false);
                        if (g_movementInputReset) {
                            g_movementInputReset(player);
                        }
                    }
                }
                if (state->IsSwimming() && isMoving && hasMoveInput) {
                    drainStamina(GetMovementStaminaCost(g_swimBase, player));
                }
            }
        }

        const auto attackState{ state->GetAttackState() };
        const auto prevAttackState{ g_prevAttackState };
        g_prevAttackState = attackState;

        // Re-arm the draw interrupt when the actor leaves the draw/aim family, so a re-draw at 0
        // stamina is interrupted again. Before the weapon gate so it also re-arms on swapping away from the bow.
        if (attackState != RE::ATTACK_STATE_ENUM::kBowDraw
            && attackState != RE::ATTACK_STATE_ENUM::kBowAttached
            && attackState != RE::ATTACK_STATE_ENUM::kBowDrawn) {
            g_drawInterruptArmed = true;
        }

        auto* mainHand{ player->GetEquippedObject(false) };
        if (!mainHand || !mainHand->IsWeapon()) {
            return;
        }
        auto* weap{ static_cast<RE::TESObjectWEAP*>(mainHand) };

        const auto type{ GetWeaponType(weap) };
        if (type != WeaponType::kBow && type != WeaponType::kCrossbow) {
            return;
        }

        // While drawing/aiming, stamina below the one-shot shot cost interrupts the draw (flash +
        // message + prevent shot). The early return keeps g_prevAttackState at the draw state so the
        // next frame sees a cancel, never a release, so no shot cost is charged.
        if (g_drawInterruptArmed) {
            // Shot cost is the stamina to fire the ammo (see GetShotCost); a missing base leaves it at 0, so no interrupt.
            const float shotCost{ GetShotCost(weap, player, type) };

            auto* interruptAvo{ player->AsActorValueOwner() };
            const float curStamina{ interruptAvo->GetActorValue(RE::ActorValue::kStamina) };
            if (curStamina < shotCost
                && (attackState == RE::ATTACK_STATE_ENUM::kBowDraw
                    || attackState == RE::ATTACK_STATE_ENUM::kBowAttached
                    || attackState == RE::ATTACK_STATE_ENUM::kBowDrawn)) {
                g_drawInterruptArmed = false;
                RE::FlashHUDMeter(RE::ActorValue::kStamina);
                ShowInsufficientStaminaMessage();
                if (g_playerControlsSub) {
                    g_playerControlsSub(RE::PlayerControls::GetSingleton(), 0x34, 2);
                }
                return;
            }
        }

        // One-shot shot cost charged at release: the drawn side is the whole draw/aim family (an early
        // release never reaches kBowDrawn); the release side is kBowReleasing/kBowReleased only, so cancels never charge.
        const bool wasDrawing{ prevAttackState == RE::ATTACK_STATE_ENUM::kBowDraw
            || prevAttackState == RE::ATTACK_STATE_ENUM::kBowAttached
            || prevAttackState == RE::ATTACK_STATE_ENUM::kBowDrawn };
        const bool isReleasing{ attackState == RE::ATTACK_STATE_ENUM::kBowReleasing
            || attackState == RE::ATTACK_STATE_ENUM::kBowReleased };
        if (wasDrawing && isReleasing) {
            float shotCost{ GetShotCost(weap, player, type) };
            if (shotCost > 0.0f) {
                auto* shotAvo{ player->AsActorValueOwner() };
                const float curStamina{ shotAvo->GetActorValue(RE::ActorValue::kStamina) };
                if (shotCost > curStamina) {
                    shotCost = curStamina;
                }
                if (shotCost > 0.0f) {
                    shotAvo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -shotCost);
                }
            }
        }

        if (attackState != RE::ATTACK_STATE_ENUM::kBowDrawn) {
            return;
        }

        RE::Setting* base{ type == WeaponType::kBow ? g_drawBowBase : g_aimCrossbowBase };
        if (!base) {
            return;
        }

        // Settings are read live via GetFloat() so the user can retune the GMSTs without a rebuild.
        float baseValue{ base->GetFloat() };
        if (baseValue < 0.0f) {
            baseValue = 0.0f;
        }

        const float rate{ baseValue * (1.0f + weap->weight / 100.0f) * GetEquipmentLoadMultiplier(player) };
        float drain{ rate * a_timer->delta };
        if (drain <= 0.0f) {
            return;
        }

        // Route through AsActorValueOwner() (runtime-relocated AVO offset); a direct
        // player->GetActorValue()/ModActorValue() bakes in the compile-time offset and crashes
        // (same pitfall as the magicka hook).
        auto* avo{ player->AsActorValueOwner() };
        const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
        if (drain > currentStamina) {
            drain = currentStamina;
        }
        if (drain > 0.0f) {
            avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -drain);
        }
    }

    // Replaces the vanilla block cost for blocked hits; unresolvable cases fall back to vanilla.
    // The consumer applies the result behind the vanilla stamina gate, so the gate, clamp, regen
    // delay and HUD meter stay consistent. weaponWeight is the ATTACKER's weapon (an arrow hit carries the bow).
    using BlockCostCalcFn = float (*)(RE::HitData*);
    BlockCostCalcFn g_originalBlockCostCalc{ nullptr };

    float BlockCostCalc_Hook(RE::HitData* a_hitData)
    {
        if (!a_hitData) {
            return g_originalBlockCostCalc(a_hitData);
        }

        // Only a successfully blocked hit pays the block cost; this flag check guarantees that and
        // degrades to vanilla if the function is ever reached for a non-blocked hit.
        if (!a_hitData->flags.any(RE::HitData::Flag::kBlocked)) {
            return g_originalBlockCostCalc(a_hitData);
        }

        // Hold the NiPointer so the blocker reference stays alive while its equipment is read.
        auto blockerHandle{ a_hitData->target.get() };
        auto* blocker{ blockerHandle.get() };
        if (!blocker) {
            return g_originalBlockCostCalc(a_hitData);
        }

        RE::Setting* base{ nullptr };
        WeaponType   baseType{ WeaponType::kUnknown };

        if (auto* offHand{ blocker->GetEquippedObject(true) }; offHand && offHand->IsArmor()) {
            auto* armo{ static_cast<RE::TESObjectARMO*>(offHand) };
            if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                base     = g_blockBase[static_cast<std::size_t>(WeaponType::kShield)];
                baseType = WeaponType::kShield;
            }
        }

        if (!base) {
            if (auto* mainHand{ blocker->GetEquippedObject(false) }; mainHand && mainHand->IsArmor()) {
                auto* armo{ static_cast<RE::TESObjectARMO*>(mainHand) };
                if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                    base     = g_blockBase[static_cast<std::size_t>(WeaponType::kShield)];
                    baseType = WeaponType::kShield;
                }
            }
        }

        if (!base) {
            if (auto* mainHand{ blocker->GetEquippedObject(false) }; mainHand && mainHand->IsWeapon()) {
                auto* weap{ static_cast<RE::TESObjectWEAP*>(mainHand) };
                const auto type{ GetWeaponType(weap) };
                if (type != WeaponType::kUnarmed && type != WeaponType::kUnknown) {
                    base     = g_blockBase[static_cast<std::size_t>(type)];
                    baseType = type;
                }
            }
        }

        if (!base || !g_blockDmgMult) {
            return g_originalBlockCostCalc(a_hitData);
        }

        float baseValue{ base->GetFloat() };
        if (baseValue < 0.0f) {
            baseValue = 0.0f;
        }
        float dmgMult{ g_blockDmgMult->GetFloat() };
        if (dmgMult < 0.0f) {
            dmgMult = 0.0f;
        }

        const float physDmg{ a_hitData->physicalDamage };
        const float pctBlocked{ a_hitData->percentBlocked };
        const float weight{ a_hitData->weapon ? a_hitData->weapon->weight : 0.0f };

        const float cost{ baseValue * (dmgMult * ((physDmg / (1.0f + pctBlocked)) * (1.0f + weight / 100.0f))) * GetEquipmentLoadMultiplier(blocker) };

#if DRAGONSONG_STAMINA_DEBUG
        logger::debug("Dragonsong stamina: block cost = {:.3f} (base type {}, physDmg {:.1f}, pctBlocked {:.3f}, weight {:.1f})",
            cost, static_cast<int>(baseType), physDmg, pctBlocked, weight);
#endif

        return cost;
    }
}

void InstallAttributesManagement()
{
    // The game registers a GMST only when its own code references it, so the ESP's fStamina*
    // settings are absent at runtime; seed them from the ESP before resolving so the lookups
    // below find them and a console `setgs` retune stays live.
    EnsureStaminaSettings();

    ResolveStaminaSettings();
#if DRAGONSONG_STAMINA_DEBUG
    LogResolvedStaminaState();
#endif

    constexpr std::uint32_t kStaminaCostCalcId{ 26429 };
    constexpr std::uint32_t kAttackGateId{ 39003 };

    if (const auto addr{ REL::RelocationID{ kStaminaCostCalcId, kStaminaCostCalcId }.address() }; addr != 0) {
        if (InstallDetour(addr, &StaminaCostCalc_Hook, g_originalCostCalc)) {
            logger::info("Dragonsong: bash cost hook installed (id {}).", kStaminaCostCalcId);
        } else {
            logger::error("Dragonsong: failed to install the bash cost hook (id {}); bash stamina disabled.", kStaminaCostCalcId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (stamina cost calc) not found for this game version; bash stamina disabled.", kStaminaCostCalcId);
    }

    if (const auto addr{ REL::RelocationID{ kAttackGateId, kAttackGateId }.address() }; addr != 0) {
        if (InstallDetour(addr, &AttackGate_Hook, g_originalGate)) {
            logger::info("Dragonsong: attack gate hook installed (id {}).", kAttackGateId);
        } else {
            logger::error("Dragonsong: failed to install the attack gate hook (id {}); bash stamina disabled.", kAttackGateId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (attack gate) not found for this game version; bash stamina disabled.", kAttackGateId);
    }

    constexpr std::uint32_t kBSTimerUpdateSEId{ 66987 };
    constexpr std::uint32_t kBSTimerUpdateAEId{ 68244 };
    const REL::RelocationID kBSTimerUpdateId{ kBSTimerUpdateSEId, kBSTimerUpdateAEId };

    if (const auto addr{ kBSTimerUpdateId.address() }; addr != 0) {
        if (InstallDetour(addr, &BSTimerUpdate_Hook, g_originalBSTimerUpdate)) {
            logger::info("Dragonsong: bow draw drain hook installed (id {}).", kBSTimerUpdateId.id());
        } else {
            logger::error("Dragonsong: failed to install the bow draw drain hook (id {}); bow draw drain disabled.", kBSTimerUpdateId.id());
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (BSTimer::Update) not found for this game version; bow draw drain disabled.", kBSTimerUpdateId.id());
    }

    constexpr std::uint32_t kBlockCostCalcId{ 26430 };

    if (const auto addr{ REL::RelocationID{ kBlockCostCalcId, kBlockCostCalcId }.address() }; addr != 0) {
        if (InstallDetour(addr, &BlockCostCalc_Hook, g_originalBlockCostCalc)) {
            logger::info("Dragonsong: block cost hook installed (id {}).", kBlockCostCalcId);
        } else {
            logger::error("Dragonsong: failed to install the block cost hook (id {}); block stamina disabled.", kBlockCostCalcId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (block cost calc) not found for this game version; block stamina disabled.", kBlockCostCalcId);
    }

    constexpr std::uint32_t kSpellCastId{ 34144 };
    constexpr std::uint32_t kMagicCasterUpdateId{ 34143 };

    if (const auto addr{ REL::RelocationID{ kSpellCastId, kSpellCastId }.address() }; addr != 0) {
        if (InstallDetour(addr, &SpellCast_Hook, g_originalSpellCast)) {
            logger::info("Dragonsong: spell cast hook installed (id {}).", kSpellCastId);
        } else {
            logger::error("Dragonsong: failed to install the spell cast hook (id {}); spell stamina disabled.", kSpellCastId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (ActorMagicCaster::SpellCast) not found for this game version; spell stamina disabled.", kSpellCastId);
    }

    if (const auto addr{ REL::RelocationID{ kMagicCasterUpdateId, kMagicCasterUpdateId }.address() }; addr != 0) {
        if (InstallDetour(addr, &Update_Hook, g_originalUpdate)) {
            logger::info("Dragonsong: spell held-charge hook installed (id {}).", kMagicCasterUpdateId);
        } else {
            logger::error("Dragonsong: failed to install the spell held-charge hook (id {}); spell held charge disabled.", kMagicCasterUpdateId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (ActorMagicCaster::Update) not found for this game version; spell held charge disabled.", kMagicCasterUpdateId);
    }

    constexpr std::uint32_t kRequestCastImplId{ 34136 };
    if (const auto addr{ REL::RelocationID{ kRequestCastImplId, kRequestCastImplId }.address() }; addr != 0) {
        if (InstallDetour(addr, &RequestCastImpl_Hook, g_originalRequestCastImpl)) {
            logger::info("Dragonsong: spell cast-start hook installed (id {}).", kRequestCastImplId);
        } else {
            logger::error("Dragonsong: failed to install the spell cast-start hook (id {}); spell stamina deny disabled.", kRequestCastImplId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (ActorMagicCaster::RequestCastImpl) not found for this game version; spell stamina deny disabled.", kRequestCastImplId);
    }

    constexpr std::uint32_t kCalcEquippedWeightSEId{ 37016 };
    constexpr std::uint32_t kCalcEquippedWeightAEId{ 38044 };
    if (const auto addr{ REL::RelocationID{ kCalcEquippedWeightSEId, kCalcEquippedWeightAEId }.address() }; addr != 0) {
        g_calcEquippedWeight = reinterpret_cast<CalcEquippedWeightFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (CalcEquippedWeight) not found for this game version; equipment load will use the cached weight.", kCalcEquippedWeightAEId);
    }
    constexpr std::uint32_t kShowNotificationId{ 52933 };
    if (const auto addr{ REL::RelocationID{ kShowNotificationId, kShowNotificationId }.address() }; addr != 0) {
        g_showNotification = reinterpret_cast<ShowNotificationFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (ShowNotification) not found for this game version; insufficient-stamina message disabled.", kShowNotificationId);
    }

    constexpr std::uint32_t kPlayerControlsSubId{ 42350 };
    if (const auto addr{ REL::RelocationID{ kPlayerControlsSubId, kPlayerControlsSubId }.address() }; addr != 0) {
        g_playerControlsSub = reinterpret_cast<PlayerControlsSubFn>(addr);
        if (InstallDetour(addr, &PlayerControlsSub_Hook, g_originalPlayerControlsSub)) {
            logger::info("Dragonsong: sneak re-entry deny hook installed (id {}).", kPlayerControlsSubId);
        } else {
            logger::error("Dragonsong: failed to install the sneak re-entry deny hook (id {}); re-entry deny disabled.", kPlayerControlsSubId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (PlayerControls::sub) not found for this game version; draw interrupt disabled.", kPlayerControlsSubId);
    }

    constexpr std::uint32_t kGetPowerAttackContextId{ 38574 };
    if (const auto addr{ REL::RelocationID{ kGetPowerAttackContextId, kGetPowerAttackContextId }.address() }; addr != 0) {
        g_getPowerAttackContext = reinterpret_cast<GetPowerAttackContextFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (power-attack context) not found for this game version; entry 27 disabled.", kGetPowerAttackContextId);
    }

    constexpr std::uint32_t kSetSneakingId{ 37951 };
    if (const auto addr{ REL::RelocationID{ kSetSneakingId, kSetSneakingId }.address() }; addr != 0) {
        if (InstallDetour(addr, &SetSneaking_Hook, g_originalSetSneaking)) {
            logger::info("Dragonsong: sneak deny hook installed (id {}).", kSetSneakingId);
        } else {
            logger::error("Dragonsong: failed to install the sneak deny hook (id {}); sneak deny disabled.", kSetSneakingId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (Actor::SetSneaking) not found for this game version; sneak deny disabled.", kSetSneakingId);
    }

    constexpr std::uint32_t kJumpId{ 37257 };
    if (const auto addr{ REL::RelocationID{ kJumpId, kJumpId }.address() }; addr != 0) {
        if (InstallDetour(addr, &Jump_Hook, g_originalJump)) {
            logger::info("Dragonsong: jump deny hook installed (id {}).", kJumpId);
        } else {
            logger::error("Dragonsong: failed to install the jump deny hook (id {}); jump deny disabled.", kJumpId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (Actor::Jump) not found for this game version; jump deny disabled.", kJumpId);
    }

    constexpr std::uint32_t kMovementInputResetId{ 37592 };
    if (const auto addr{ REL::RelocationID{ kMovementInputResetId, kMovementInputResetId }.address() }; addr != 0) {
        g_movementInputReset = reinterpret_cast<MovementInputResetFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (movement-input reset) not found for this game version; force-unsneak movement reset disabled.", kMovementInputResetId);
    }

    // Must stay last: its early returns would skip any hook installed after this block.
    const auto target{ REL::RelocationID{ kSendActorValueUpdateId, kSendActorValueUpdateId }.address() };
    if (target == 0) {
        logger::error("Dragonsong: Address Library id {} (Actor::SendActorValueUpdate) not found for this game version; magicka regen delay disabled.", kSendActorValueUpdateId);
        return;
    }

    RE::Setting* setting{ nullptr };
    if (auto collection{ RE::GameSettingCollection::GetSingleton() }) {
        setting = collection->GetSetting("fMagickaRegenDelayMax");
    }
    if (!setting) {
        logger::error("Dragonsong: fMagickaRegenDelayMax setting not found; magicka regen delay disabled.");
        return;
    }
    g_magickaRegenDelayMax = setting->GetFloat();

    if (!InstallDetour(target, &SendActorValueUpdate_Hook, g_originalSendActorValueUpdate)) {
        logger::error("Dragonsong: failed to install the SendActorValueUpdate detour; magicka regen delay disabled.");
        return;
    }

    logger::info("Dragonsong: magicka regen delay hook installed (fMagickaRegenDelayMax = {}).", g_magickaRegenDelayMax);
}