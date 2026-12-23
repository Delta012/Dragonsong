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
    // ---- Regen delay on depletion (magicka + stamina) -------------------------------------

    // Actor::SendActorValueUpdate — Address Library id 38470.
    constexpr std::uint32_t kSendActorValueUpdateId{ 38470 };

    // Real signature (MSVC shared-slot): (Actor* rcx, ActorValue rdx, float old xmm2, float delta xmm3, uint64 stack).
    // Param 3 is a FLOAT in xmm2, NOT a uint32 in r8 — declaring it uint32 left xmm2 unset when
    // forwarding to the original, so the per-AV handler received garbage. Match the real ABI exactly.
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
                // Vanilla SendActorValueUpdate already sets the stamina regen delay from
                // fDamagedStaminaRegenDelay on any negative delta, and vanilla UpdateRegenDelay
                // clamps it to fStaminaRegenDelayMax. But CommonLib's AIProcess::UpdateRegenDelay
                // writes unconditionally with no clamp, so the mod-side write below must replicate
                // the vanilla max-guard: only raise the delay, never lower it, and clamp to the max.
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

    // ---- Stamina cost system -------------------------------------------------------------

    // Weapon categories the stamina formulas key off. kUnarmed is the unarmed category (attack only); kShield is
    // a shield (block/bash only); kUnknown is a weapon carrying no recognized WeapType keyword
    // (its cost behavior is decided in the per-action steps, not here).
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

    // WeapType keyword -> weapon type. Editor IDs verified against the loaded plugins
    // (vanilla: Skyrim.esm; Katana/Spear/Longspear/Quarterstaff/Crossbow: Dragonsong.esp).
    // Checked in this fixed order purely as a deterministic tiebreak — the user guarantees one
    // keyword per weapon, so ordering never changes the result in practice.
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

    // Per-weapon-type base cost setting names, verified against Dragonsong.esp. nullptr means that
    // category has no base for the type: Unarmed is attack-only, Shield is block/bash-only.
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
    // Movement stamina base settings (sprint/sneak/jump/swim). Each is a per-second or one-shot
    // base scaled at use time by GetEquipmentLoadMultiplier(actor).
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

    // "You don't have enough Stamina" HUD message. The string lives in the user's GMST
    // sActionInsufficientStamina (Dragonsong.esp, FormID 0x0D17DE); it is inserted into the
    // GameSettingCollection by EnsureStaminaSettings() if absent, resolved by name here, and read
    // live via GetString() at use time so a `setgs` retune is picked up without a rebuild.
    RE::Setting* g_insufficientStaminaMsg = nullptr;

    // Vanilla HUD notification: ShowNotification (Address Library id 52933), a FREE function
    // void ShowNotification(const char* msg, const char* a2, bool a3). RE'd from the AE 1.6.1170
    // exe: the magicka "You don't have enough Magicka" path calls it as ShowNotification(msg, 0, 1)
    // (GetMagicCastFailReason(1) -> msg; the item-charge path is identical). a2 is a UI menu/sound
    // name ("UIMenuCancel" in the cast-failure callers) or null; a3 is always true. Resolved once at
    // install; called with the live GMST string.
    using ShowNotificationFn = void (*)(const char*, const char*, bool);
    ShowNotificationFn g_showNotification{ nullptr };

    // Draw/aim interrupt on stamina depletion (v5): call PlayerControls::sub (Address Library id
    // 42350) with (gPlayerControls, 0x34, 2) — the EXACT call the R-key handler
    // (ReadyWeaponHandler::ProcessButton, id 42428) tail-calls to lower a bow mid-draw (bow stays
    // equipped, hands lower, no shot). Do NOT regress to v4 (NotifyAnimationGraph "bowReset":
    // changed state but did not lower, nothing for crossbow) or v3 (Character::sub sheathe, id
    // 37169: sheathed instead of lowering). Null-guarded; a missing id only disables the interrupt.
    using PlayerControlsSubFn = std::uint64_t (*)(RE::PlayerControls*, int, int);
    PlayerControlsSubFn g_playerControlsSub{ nullptr };
    // Trampoline for the PlayerControls::sub detour (sneak re-entry deny). Set by InstallDetour;
    // g_playerControlsSub points at the detoured address, so existing callers (bow draw, force-
    // unsneak) route through PlayerControlsSub_Hook, whose gate allows them.
    PlayerControlsSubFn g_originalPlayerControlsSub{ nullptr };

    // One-shot guard for the draw interrupt: the PlayerControls::sub call is triggered once per
    // draw episode and re-armed when the actor leaves the draw/aim family (attack state no longer
    // kBowDraw/Attached/Drawn), so a re-draw attempt at insufficient stamina is interrupted again.
    bool g_drawInterruptArmed{ true };

    // Display the insufficient-stamina message (player-only; callers guard). Reads the GMST string
    // live. No-op if the setting or the function pointer is unresolved.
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

    // ---- ESP GMST runtime seeding ---------------------------------------------------------
    // Dragonsong.esp is the single source of truth for every GMST this DLL consumes. The game
    // registers a GMST in GameSettingCollection only when its own code references that name, so
    // the custom fStamina* settings defined in Dragonsong.esp are NOT present at runtime. Parse
    // Dragonsong.esp here and seed each Setting with the ESP's value, so the user's ESP edits take
    // effect at runtime with no rebuild. Nothing is hard-coded: a GMST absent from the ESP is left
    // absent (ResolveStaminaSetting logs NOT FOUND and the feature falls back to vanilla), and for
    // GMSTs the game itself registers (fStaminaRegenDelayMax, fMagickaRegenDelayMax) the ESP value
    // wins by overwriting the existing Setting in place.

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

    // Parse every GMST record in a loaded plugin's raw bytes into name -> value. Faithful port of
    // the standalone-verified parser (byte-identical to the Python ground truth on Dragonsong.esp).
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
    // virtual path resolves under Mod Organizer 2. Locates the plugin via TESDataHandler, then tries
    // the TESFile's path members and the bare mod name. Returns false (and logs) on any failure so
    // the caller can fall back to DLL-side defaults.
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

    // Seed every consumed GMST from the parsed ESP values; see the ESP GMST runtime seeding banner.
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
        // fMagickaRegenDelayMax is read by value in InstallAttributesManagement; seed it here so
        // that read picks up the ESP value instead of the game-registered one.
        seedFloat("fMagickaRegenDelayMax");
        seedFloat("fStaminaSprintBase");
        seedFloat("fStaminaSneakBase");
        seedFloat("fStaminaJumpBase");
        seedFloat("fStaminaSwimBase");

        // Vanilla sprint drain is REPLACED by fStaminaSprintBase x
        // equipment-load multiplier (applied in BSTimerUpdate_Hook, gated on IsSprinting). Zero
        // the three game-registered vanilla sprint GMSTs so the vanilla drain contributes 0.
        // They are not in the ESP, so they are zeroed in place rather than seeded.
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaDrainMult") }) {
            s->SetFloat(0.0f);
        }
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaWeightBase") }) {
            s->SetFloat(0.0f);
        }
        if (RE::Setting* s{ collection->GetSetting("fSprintStaminaWeightMult") }) {
            s->SetFloat(0.0f);
        }

        // String GMST: the insufficient-stamina HUD message.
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

    // Map a weapon to its stamina category. No weapon is kUnarmed; a weapon with no
    // recognized WeapType keyword is kUnknown. Used by the per-action cost steps.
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

    // ---- Equipment-load (carry-weight) stamina multiplier (Step 7, Part B) -----------------
    // Linear multiplier applied to ALL stamina costs (normal/power/bash attacks, block, bow drain,
    // shot, spell cast). ratio = equipped weight / GetActorValue(kCarryWeight), clamped to [0, 1];
    // the equipped weight is recomputed fresh via Actor::CalcEquippedWeight (see below), NOT the
    // stale GetEquippedWeight() cache. factor = 0.5 + 1.5 * ratio: x0.5 at 0% load (nothing
    // equipped), x2.0 at 100% load (equipped == carry capacity), linear in between. maxCarry <= 0
    // -> x1.0 (degenerate). Denominator is kCarryWeight via AsActorValueOwner() (NOT
    // GetTotalCarryWeight).

    // Actor::CalcEquippedWeight — Address Library id SE 37016 / AE 38044 (RVA 0x6a3330, AE 1.6.1170).
    // float(Actor* this). Recomputes the full worn/equipped weight by walking the actor's inventory
    // (ExtraContainerChanges) and summing the weight of EVERY entry whose equip-flag bits 6/7 are set
    // — i.e. all equipped items, not just one slot. It also refreshes the ActorRuntimeData.equippedWeight
    // cache as a side effect. GetEquippedWeight() instead returns that cache whenever it is >= 0, and the
    // game's incremental cache update lags (observed in testing: only the chest piece counted, and swapping
    // other gear did not move the multiplier), so we call CalcEquippedWeight() directly to force a fresh
    // full recalculation. It is private in CommonLibSSE, so it is reached through a function pointer
    // resolved once at install; the call site is null-guarded and falls back to GetEquippedWeight().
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

    // ---- Movement stamina (sprint/sneak/jump/swim) -----------------------------------------
    // Shared cost formula: base x equipment-load multiplier. base is the per-action GMST
    // (fStaminaSprintBase / fStaminaSneakBase / fStaminaJumpBase / fStaminaSwimBase), read live
    // via GetFloat(); negatives clamp to 0; a missing base contributes 0 (feature disabled).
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

    // ---- Spell-cast stamina (Step 7, Part C) ------------------------------------------------
    // NEW spell-cast stamina formula (replaces the old additive rule). Single cast:
    // fStaminaSpellCastBase x (1 + skillLevel/100); dual cast multiplies by fStaminaDualCastMult;
    // a concentration spell uses the Single formula at the moment of use and
    // fStaminaConcSpellCastBase x (1 + skillLevel/100) per second while held. skillLevel = the
    // minimum skill level of the spell's FIRST magic effect. Settings are read live via GetFloat()
    // (cached pointers, never baked values); a missing base setting contributes no charge
    // (early-return 0.0), a missing dual-cast mult is x1.0, negatives clamp to 0 — no hard-coded
    // literals. The equipment-load multiplier (Part B) is applied by the hooks to both the one-shot
    // and the per-second held charge. RequestCastImpl_Hook denies spells at cast start when stamina
    // is below the one-shot cost (insufficient-stamina message included, same as attack/bash); the
    // charge itself still clamps at 0 via the AVO.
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

    // ActorMagicCaster::RequestCastImpl detour — Address Library id 34136 (AE), the real cast-start
    // entry point. Virtual slot 03: void RequestCastImpl(). The castdriver calls this for real cast
    // attempts; the magic menu never does (it queries castability through Actor::CheckCast, vtable
    // slot 110, which forwards to ActorMagicCaster::CheckCast). Denying here — by skipping the
    // original call — refuses the cast before SpellCast charges the one-shot stamina, and never
    // fires for menu queries (no grey-out) or mid-channel (the channel is maintained by Update, not
    // RequestCastImpl). The deny covers ALL casting types (incl. concentration, whose per-second
    // channel drain still lives in Update_Hook).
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

    // ActorMagicCaster::SpellCast detour — Address Library id 34144 (AE), the one-shot "used"
    // charge (virtual slot 09). Charges the Single-Cast formula (heldConcentration=false: this is
    // the "used" moment, even for concentration spells) x the equipment-load multiplier, then
    // tail-calls the original. Charge routes through AsActorValueOwner() (runtime-relocated AVO
    // offset), never a direct Actor* ModActorValue — a compile-time offset crashes.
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

    // ActorMagicCaster::Update detour — Address Library id 34143 (AE), the per-second held charge.
    // Virtual slot 1D (SE/AE): void Update(float a_delta). Charges ONLY concentration spells while
    // the caster is actively casting them (held gate: state == kCasting && WhoIsCasting() != 0 &&
    // castingType == kConcentration), at ConcFormula x equipment-load multiplier x deltaTime per
    // frame. The state == kCasting gate suppresses the drain during the charge-up/countdown phase
    // (states 2/4); it runs only once the spell is fired and held. Then tail-calls the original.
    // Charge routes through AsActorValueOwner() as above.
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
                // Deny threshold is the PER-SECOND channel cost (ConcFormula x load multiplier), not
                // the per-frame slice: the per-frame cost (~0.02) sits far below any realistic stamina
                // floor, so a per-frame check never trips before the channel is already dead. The
                // channel stops once the caster cannot sustain one more second of channeling.
                const float perSecondCost{ ComputeSpellStaminaCost(spell, dualCast, true) * GetEquipmentLoadMultiplier(actor) };
                const float frameCost{ perSecondCost * a_delta };
                if (frameCost > 0.0f) {
                    if (auto* avo{ actor->AsActorValueOwner() }) {
                        const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
                        if (currentStamina < perSecondCost) {
                            // Deny continuing the channel: the caster cannot sustain another second of
                            // channeling. Flash + message (player only), then interrupt the cast so the
                            // channeling stops; the original Update below sees the interrupted state.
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

    // ---- Bash stamina (Step 4): cost-calc hook + attack-gate wrapper ------------------------

    // Side channel bridging the cost-calc hook (computes the attack cost and knows whether the
    // actor can afford it) and the attack-gate wrapper (decides allow/deny). The game calls the
    // two at different points; this carries the verdict between them. Single-threaded game code,
    // so no synchronization is needed. Carries normal/power/bash verdicts (Step 4+).
    struct AttackGateSideChannel
    {
        bool deny = false;      // true when the last computed attack cost exceeds current stamina
        bool isPlayer = false;  // true when the attacking actor is the player (only the player flashes)
    };
    inline AttackGateSideChannel g_attackGate{};

    // Stamina-cost calculator — Address Library id 26429. float(ActorValueOwner*, BGSAttackData*).
    using CostCalcFn = float (*)(RE::ActorValueOwner*, RE::BGSAttackData*);
    CostCalcFn g_originalCostCalc{ nullptr };

    // Recover the Actor that owns an ActorValueOwner. Actor inherits ActorValueOwner at
    // 0xB0 (SE) / 0xB8 (AE); mirrors REL::RelocateMemberIfNewer (Relocation.h:1052). The offset
    // is runtime-versioned so the same binary works on SE and AE — never hardcode it.
    RE::Actor* GetActorFromAVO(RE::ActorValueOwner* a_avo)
    {
        const auto offset = (REL::Module::get().version().compare(SKSE::RUNTIME_SSE_1_6_629)
                             == std::strong_ordering::less) ? 0xB0 : 0xB8;
        return reinterpret_cast<RE::Actor*>(reinterpret_cast<std::uintptr_t>(a_avo) - offset);
    }

    // Power-attack context getter — Address Library id 38574 (RVA 0x6b76c0, AE 1.6.1170).
    // void*(Actor* a_actor, int32_t a_flag). Vanilla power-attack stamina obtains an opaque context
    // pointer here, then feeds it to BGSEntryPoint::HandleEntryPoint(kModPowerAttackStamina, actor,
    // context, &cost) so entry-27 perks can mutate the final cost. Resolved once at install; the
    // entry-27 call is null-guarded so a missing id only disables entry 27.
    using GetPowerAttackContextFn = void* (*)(RE::Actor*, std::int32_t);
    GetPowerAttackContextFn g_getPowerAttackContext{ nullptr };

    float StaminaCostCalc_Hook(RE::ActorValueOwner* a_avo, RE::BGSAttackData* a_attackData)
    {
        if (!a_attackData || !a_avo) {
            return g_originalCostCalc(a_avo, a_attackData);
        }

        // Recover the Actor that owns the ActorValueOwner (runtime-versioned offset, see below).
        auto* actor{ GetActorFromAVO(a_avo) };
        if (!actor) {
            return g_originalCostCalc(a_avo, a_attackData);
        }

        const bool isBash{ a_attackData->data.flags.all(RE::AttackData::AttackFlag::kBashAttack) };
        const bool isPower{ a_attackData->data.flags.all(RE::AttackData::AttackFlag::kPowerAttack) };

        if (isBash) {
            // ---- Bash (Step 4): detect the bashing item (shield priority). ----
            RE::Setting* base   = nullptr;
            float        weight = 0.0f;

            // 1. Off-hand shield takes priority over the main hand.
            if (auto* offHand{ actor->GetEquippedObject(true) }; offHand && offHand->IsArmor()) {
                auto* armo{ static_cast<RE::TESObjectARMO*>(offHand) };
                if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                    base   = g_bashBase[static_cast<std::size_t>(WeaponType::kShield)];
                    weight = armo->weight;
                }
            }

            // 2. Else main-hand weapon.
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

            // 3. No usable base (Unarmed / unknown / dual-wield / nothing equipped) -> vanilla fallback.
            if (!base) {
                return g_originalCostCalc(a_avo, a_attackData);
            }

            // Known limitation (Step 4): vanilla also folds perk entry points such as
            // kModPowerAttackStamina (27) into the bash cost via a raw eval call (0x140385f30) that has
            // no clean CommonLibSSE wrapper. We deliberately do NOT replicate them, so perk-based bash
            // stamina modifiers are not applied here. (Decided 2026-12-16: skip + document.)
            // New cost = (base x staminaMult) x (1 + weight/100). Settings are read live via GetFloat()
            // so the user can retune the GMSTs without a rebuild; negatives clamp to 0 (hard cond. 5).
            float bashBase{ base->GetFloat() };
            if (bashBase < 0.0f) {
                bashBase = 0.0f;
            }
            const float staminaMult{ a_attackData->data.staminaMult };  // game data, not clamped
            float cost{ (bashBase * staminaMult) * (1.0f + weight / 100.0f) };

            // Power bash (kBashAttack AND kPowerAttack) scales by fStaminaPowerBashMult.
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

            // Equipment-load multiplier (Part B): scale the final bash cost by carry weight.
            cost *= GetEquipmentLoadMultiplier(actor);

            // Record the affordability verdict for the gate wrapper.
            const float currentStamina{ a_avo->GetActorValue(RE::ActorValue::kStamina) };
            g_attackGate.deny     = (currentStamina < cost);
            g_attackGate.isPlayer = (actor == RE::PlayerCharacter::GetSingleton());

            return cost;
        }

        // ---- Normal + power attacks (Step 5): FINAL FORMULA SET items 1/2/5/6. ----
        // A dual-wield POWER attack averages both weapons (item 6); every other attack (a normal
        // attack, or a power attack with a single weapon) uses the attacking hand's weapon
        // (items 1/5). Unarmed (no weapon in the attacking hand) uses the Unarmed base. A weapon with
        // no recognized WeapType keyword (kUnknown) or a missing GMST falls back to vanilla
        // (hard condition 5). Settings are read live via GetFloat(); negatives clamp to 0.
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
            // Item 6: dual-wield power attack = ((baseL+baseR)/2 x staminaMult) x (1 + ((wL+wR)/2)/100)
            // x fStaminaPowerAttackMult.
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
            // Items 1/5: the attacking hand's weapon. IsLeftAttack() is the game's own hand
            // selection (Actor::GetAttackingWeapon uses it). Hands are independent: an empty
            // attacking hand is unarmed even if the other hand holds a weapon.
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

        // cost = (base x staminaMult) x (1 + weight/100); power attacks scale by fStaminaPowerAttackMult.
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

        // Equipment-load multiplier (Part B): scale the final attack cost by carry weight.
        cost *= GetEquipmentLoadMultiplier(actor);

        // Entry 27 (Part A): kModPowerAttackStamina, power attacks only, on the final cost.
        // Runs AFTER the power multiplier and the equipment-load multiplier so entry-27 perks see
        // the fully-computed value (matches vanilla). In/out float: perks mutate cost in place.
        if (isPower && g_getPowerAttackContext) {
            void* context{ g_getPowerAttackContext(actor, 0) };
            RE::BGSEntryPoint::HandleEntryPoint(
                RE::BGSEntryPoint::ENTRY_POINT::kModPowerAttackStamina, actor, context, &cost);
        }

        // Record the affordability verdict for the gate wrapper.
        const float currentStamina{ a_avo->GetActorValue(RE::ActorValue::kStamina) };
        g_attackGate.deny     = (currentStamina < cost);
        g_attackGate.isPlayer = (actor == RE::PlayerCharacter::GetSingleton());

        return cost;
    }

    // Attack gate — Address Library id 39003. uint64_t(uintptr_t x4). The gate decides whether an
    // attack may be initiated. We WRAP it rather than reimplement it: its refcounted
    // BGSAttackDataMap__GetAttackData lookup and type-tag extraction are unexposed in CommonLibSSE,
    // and reimplementing risks a crash/leak. The wrapper keeps the original's lookup and only
    // tightens the allow->deny decision using the verdict the cost-calc hook stored above.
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
                // Mirror vanilla's "You don't have enough Magicka" HUD notification (ShowNotification,
                // id 52933) with the user's sActionInsufficientStamina GMST string, read live.
                ShowInsufficientStaminaMessage();
            }
            // Mirror the vanilla deny-field write (prior Ghidra RE, AE 1.6.1170).
            *reinterpret_cast<std::int32_t*>(p2 + 0x38) = -1;
            return 0;
        }

        // The vanilla gate already denied the swing (e.g. stamina hit exactly 0: its
        // "allow if cost<=0 || stamina>0" check fails), but our side-channel says the attack
        // cannot be afforded. Vanilla already flashed the meter on its own deny, so only add the
        // message here — no second flash, no deny-field rewrite.
        if ((result & 0xFF) == 0 && g_attackGate.deny && g_attackGate.isPlayer) {
            ShowInsufficientStaminaMessage();
        }

        return result;
    }

    // ---- Movement stamina: sneak deny + jump deny (manual signatures) -----------------------
    // Actor::SetSneaking (relib 37951) and Actor::Jump (relib 37257) are NOT declared in
    // CommonLibSSE, so they are resolved by Address Library id with manual signatures. SetSneaking
    // is a standard setter (void(Actor*, bool)); Jump's signature is a best guess (bool(Actor*,
    // bool)) — on x64 an extra/ignored argument is harmless, but a wrong signature crashes on call,
    // so verify in-game.
    using SetSneakingFn = void (*)(RE::Actor*, bool);
    SetSneakingFn g_originalSetSneaking{ nullptr };

    // Force-unsneak (vanilla force-exit): FUN_14067fac0 (relib 37592) resets the movement input
    // state (clears movement-state bits 10-13 of the character controller). Part of the vanilla
    // force-exit sequence replicated when stamina runs out mid-sneak. void(Actor*).
    using MovementInputResetFn = void (*)(RE::Actor*);
    MovementInputResetFn g_movementInputReset{ nullptr };

    using JumpFn = bool (*)(RE::Actor*, bool);
    JumpFn g_originalJump{ nullptr };

    void SetSneaking_Hook(RE::Actor* a_actor, bool a_sneak)
    {
        // Deny STARTING to sneak (a_sneak == true) for the player when stamina cannot sustain it.
        // Stopping (a_sneak == false) is always allowed. The force-unsneak from the drain logic
        // calls g_originalSetSneaking directly, bypassing this hook.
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
        // One-shot jump stamina cost for the player. Deny (skip the original) when stamina cannot
        // afford the jump; otherwise charge the cost after the jump succeeds.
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

    // ---- Sneak re-entry deny (posture lever) ------------------------------------------------
    // The voluntary sneak entry (SneakHandler::ProcessButton, id 42431) and the Papyrus
    // StartSneaking both assert the crouch posture by calling PlayerControls::sub (id 42350)
    // with (controls, 0x3b, 2) BEFORE Actor::SetSneaking sets the 0x200 movement flag (which
    // happens later via the anim-graph event). The SetSneaking deny (above) blocks the flag but
    // NOT the posture, so below the sneak-walk cost the player could re-enter a "zombie sneak"
    // (crouched + sneak-walking, IsSneaking()==false, no drain, force-unsneak never re-fires).
    // This detour blocks the posture lever. The gate is safe for every other caller of the shared
    // dispatcher: bow draw uses actionID 0x34, jump/swim use other ids, and the vanilla force-exit
    // + force-unsneak call it with IsSneaking()==true (allowed).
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

    // ---- Step 6: bow draw + crossbow aim stamina drain + shot cost (FINAL FORMULA SET 8/9) ----
    //
    // Vanilla has NO bow-draw / crossbow-aim stamina path: the fStaminaDrawBowBase and
    // fStaminaAimCrossbowBase GMSTs are absent from the exe (verified by ASCII string search over
    // the AE 1.6.1170 .text), so this drain is entirely new. It hooks BSTimer::Update — the
    // per-frame tick — which is global, so the effect is naturally player-only: each frame we read
    // the player's attack state and, while a bow is fully drawn or a crossbow is loaded-and-aiming,
    // drain stamina at a per-second rate scaled by the weapon's weight.
    //
    // Drain rate = base x (1 + weaponWeight/100), base = fStaminaDrawBowBase (bow) or
    // fStaminaAimCrossbowBase (crossbow). staminaMult is FIXED at 1.0: the draw GMSTs have no
    // BGSAttackData on their path (the cost-calc callers are attack paths only), so there is no
    // per-attack multiplier to apply.
    //
    // Drain gating (user feedback 2026-12-18): drain ONLY in the fully-drawn / loaded-and-aiming
    // phase (kBowDrawn). The draw animation (kBowDraw/kBowAttached), the crossbow reload, and the
    // equip/unsheath phases do NOT drain; neither do the release phases (kBowReleasing/kBowReleased).
    //
    // Shot cost (spec: "a bow or crossbow shot costs the base of its type, paid at the moment the
    // shot is released"): vanilla shots are free and never route through ApplyAttackStaminaCost /
    // the cost-calc (id 26429), so the one-shot base fStaminaAttack{Bow,Crossbow}Base x
    // (1 + weight/100) is charged here instead — on the frame the attack state leaves ANY draw /
    // aim phase (kBowDraw/kBowAttached/kBowDrawn) for a release phase (kBowReleasing/kBowReleased).
    // The drawn side must cover the whole family: a bow released BEFORE full draw never sits in
    // kBowDrawn (user feedback 2026-12-18 — it is still in kBowDraw/kBowAttached), so gating on
    // kBowDrawn alone missed early releases. The release side stays strict so cancels (state ->
    // kNone, or a weapon swap caught by the type gate above) never charge. staminaMult fixed at
    // 1.0 (no BGSAttackData on this path — same convention as the drain). Clamped to current
    // stamina (never negative).
    //
    // No HUD flash here: the drain is continuous and the stamina meter already shows it falling;
    // the one-shot FlashHUDMeter is reserved for the attack-gate deny (Steps 4/5).

    // Shot cost = fStaminaAttack{Bow,Crossbow}Base x (1 + weaponWeight/100) x equipment-load
    // multiplier. Single source of truth for the draw-interrupt deny threshold and the release
    // one-shot charge (both call this, so the formula cannot drift). Missing base -> 0 (free shot:
    // no interrupt, no charge). Negatives clamp to 0.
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

    // Previous frame's attack state — detects the drawn/aiming -> release transition (the moment a
    // shot is released, when the one-shot shot cost is charged). File-local to this hook.
    RE::ATTACK_STATE_ENUM g_prevAttackState{ RE::ATTACK_STATE_ENUM::kNone };

    void BSTimerUpdate_Hook(RE::BSTimer* a_timer, std::int32_t a_currentTicks)
    {
        // Call the original first so delta/pauseCount reflect this frame's tick.
        g_originalBSTimerUpdate(a_timer, a_currentTicks);

        // Paused (menu / console) -> no drain. pauseCount is a nested Pause()/Unpause() refcount.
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

        // ---- Swim drained state (computed before the regen block so regen can be blocked) ----
        // While swimming with insufficient stamina the actor is "drained": stamina regen is blocked
        // (below) and the swim movement type is swapped to the drained variant (MovementTypeReplacement).
        // The drained state persists while in water and clears when the actor stops swimming. The
        // flash + message fires once on the transition INTO the drained state (g_prevSwimDrained).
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

        // ---- Stamina regen blocking (power attack / blocking / spell charging) ----
        // Suppress stamina regen while the player is power attacking, blocking, or charging/casting
        // a spell (mirrors how magicka does not regen while a spell is charging). The game gates
        // regen on the per-AV regen delay (HighProcessData.staminaRegenDelay): while delay > 0, no
        // regen. We re-raise the delay every frame while any of these states is active, so regen
        // stays blocked for the whole state. Max-guard (only raise, never lower) preserves a larger
        // depletion regen delay set by the SendActorValueUpdate hook (fStaminaRegenDelayMax). The
        // value must exceed the largest expected frame delta so the countdown never reaches 0
        // between frames (60 fps delta ~0.017, 30 fps ~0.033); 0.1 is safe down to ~10 fps. When
        // the state ends the delay counts down from here, so regen resumes almost immediately.
        // Placed before the bow/crossbow weapon gate so it runs for every weapon (and unarmed /
        // spellcasting).
        {
            constexpr float kRegenBlockDelay{ 0.1f };
            if (player->IsPowerAttacking() || player->IsBlocking() || player->WhoIsCasting() != 0 || swimDrained) {
                const float currentDelay{ player->GetRegenDelay(RE::ActorValue::kStamina) };
                if (kRegenBlockDelay > currentDelay) {
                    player->UpdateRegenDelay(RE::ActorValue::kStamina, kRegenBlockDelay);
                }
            }
        }

        // ---- Movement stamina drains (sprint / sneak / swim) --------------------------------
        // Per-second drains, placed before the bow/crossbow weapon gate so they run for every
        // weapon (and unarmed). Each is gated on the corresponding actor state and uses the shared
        // movement cost formula: base x equipment-load multiplier, as a per-second rate scaled by
        // the frame delta. Clamped to current stamina (never negative).
        //
        // Skipped entirely while the game is paused (menu open): the actor-state bits (sprinting /
        // moving / sneaking / swimming) and the velocity are stale then, so draining would burn
        // stamina "for no reason". The pauseCount guard above does not catch most menus;
        // UI::GameIsPaused does. IsShowingMenus is deliberately not used: its menuSystemVisible
        // flag reads true during normal play, which blocked every drain.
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
                // Player movement check. Actor::IsMoving() reads the NPC AI movementController,
                // which is null for the player, so it always returns false and blocked all three
                // drains below. Use the character controller's actual linear velocity instead
                // (Actor::GetLinearVelocity -> process -> charCtrl -> velocity), which is set for
                // the player. The epsilon filters idle jitter (<1 u/s) and small vertical bobbing;
                // walking is ~80 u/s and sneaking ~40 u/s, so 5.0 cleanly separates moving from still.
                constexpr float kMoveEpsilon{ 5.0f };
                RE::NiPoint3 moveVel;
                player->GetLinearVelocity(moveVel);
                const bool isMoving{ moveVel.Length() > kMoveEpsilon };
                // Sprint: replaces the vanilla sprint drain (vanilla sprint GMSTs zeroed at install).
                // Gated on the velocity check so the drain only runs while actually sprint-moving.
                if (state->IsSprinting() && isMoving) {
                    drainStamina(GetMovementStaminaCost(g_sprintBase, player));
                }
                // Sneak: per-second drain while sneak-MOVING (gated on the velocity check so standing
                // still in sneak mode does not drain). When stamina can no longer sustain sneaking
                // (below the per-second cost, mirroring the SetSneaking deny threshold), force the
                // actor out of the sneak state so the player cannot sneak-walk on insufficient stamina.
                if (state->IsSneaking()) {
                    const float sneakCost{ GetMovementStaminaCost(g_sneakBase, player) };
                    if (isMoving) {
                        drainStamina(sneakCost);
                    }
                    if (moveAvo->GetActorValue(RE::ActorValue::kStamina) < sneakCost && g_originalSetSneaking) {
                        // Replicate the vanilla force-exit (BSTEventSink_UserEventEnabledEvent_::Handle):
                        // process the sneak-action release through PlayerControls (id 42350, action 0x3b,
                        // value 2), clear the sneak state, then reset the movement input (id 37592). This
                        // releases the crouch posture AND the stealth HUD while the actor keeps moving;
                        // the v1 per-frame sneak-bit clear did not release the posture.
                        if (g_playerControlsSub) {
                            g_playerControlsSub(RE::PlayerControls::GetSingleton(), 0x3b, 2);
                        }
                        g_originalSetSneaking(player, false);
                        if (g_movementInputReset) {
                            g_movementInputReset(player);
                        }
                    }
                }
                // Swim: per-second drain while actually swimming (moving through water). Gated on
                // the velocity check so merely being in water (treading/standing) does not drain. The
                // drained state (no-regen + movement type swap) is handled above and stays keyed on
                // the swim state.
                if (state->IsSwimming() && isMoving) {
                    drainStamina(GetMovementStaminaCost(g_swimBase, player));
                }
            }
        }

        const auto attackState{ state->GetAttackState() };
        const auto prevAttackState{ g_prevAttackState };
        g_prevAttackState = attackState;

        // Re-arm the draw interrupt once the actor leaves the draw/aim family, so a re-draw
        // attempt at 0 stamina is interrupted again. Placed before the weapon gate so it also
        // re-arms when the player swaps away from the bow entirely.
        if (attackState != RE::ATTACK_STATE_ENUM::kBowDraw
            && attackState != RE::ATTACK_STATE_ENUM::kBowAttached
            && attackState != RE::ATTACK_STATE_ENUM::kBowDrawn) {
            g_drawInterruptArmed = true;
        }

        // The bow / crossbow is held in the main hand while drawing or aiming.
        auto* mainHand{ player->GetEquippedObject(false) };
        if (!mainHand || !mainHand->IsWeapon()) {
            return;
        }
        auto* weap{ static_cast<RE::TESObjectWEAP*>(mainHand) };

        const auto type{ GetWeaponType(weap) };
        if (type != WeaponType::kBow && type != WeaponType::kCrossbow) {
            return;  // not a bow / crossbow -> no drain, no shot cost
        }

        // ---- Draw/aim interrupt on insufficient stamina ----
        // While a bow/crossbow is drawn or aimed, if stamina drops below the one-shot shot cost
        // (the stamina required to fire the ammo), the shot can no longer be afforded: interrupt the
        // draw (hands lower, weapon comes down), flash the stamina meter, show the insufficient-
        // stamina message, and prevent the shot. Covers the whole draw/aim family
        // (kBowDraw/kBowAttached/kBowDrawn) so a re-draw attempt at insufficient stamina is blocked
        // too. Calls PlayerControls::sub(gPlayerControls, 0x34, 2) — the EXACT call the R-key
        // (ReadyWeaponHandler::ProcessButton, id 42428) makes for this state — which lowers the bow
        // (bow stays equipped, hands lower, draw animation stops) and fires no shot. One-shot per
        // draw episode (g_drawInterruptArmed), re-armed above when the actor leaves the draw family.
        // The early return keeps g_prevAttackState at the draw state so the next frame sees a cancel
        // (draw -> kNone), never a release, so no shot cost charged.
        if (g_drawInterruptArmed) {
            // Shot cost = the stamina required to fire the ammo (formula in GetShotCost). A missing
            // base leaves shotCost at 0 (free shot -> no interrupt), matching the release branch.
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

        // ---- One-shot shot cost, charged at the moment the shot is released ----
        // Drawn side = the whole draw/aim family (an early release never reaches kBowDrawn);
        // release side = kBowReleasing/kBowReleased only, so cancels never charge.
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

        // ---- Per-second draw / aim drain, only while fully drawn / loaded-and-aiming ----
        if (attackState != RE::ATTACK_STATE_ENUM::kBowDrawn) {
            return;
        }

        RE::Setting* base{ type == WeaponType::kBow ? g_drawBowBase : g_aimCrossbowBase };
        if (!base) {
            return;  // missing setting -> no drain (vanilla behavior)
        }

        // Settings are read live via GetFloat() so the user can retune the GMSTs without a
        // rebuild; negatives clamp to 0 (hard condition 5).
        float baseValue{ base->GetFloat() };
        if (baseValue < 0.0f) {
            baseValue = 0.0f;
        }

        // rate = base x (1 + weight/100) x equiploadFactor; staminaMult fixed at 1.0 (see comment above).
        const float rate{ baseValue * (1.0f + weap->weight / 100.0f) * GetEquipmentLoadMultiplier(player) };
        float drain{ rate * a_timer->delta };
        if (drain <= 0.0f) {
            return;
        }

        // Clamp to the current stamina so the drain never pushes the damage modifier past zero.
        // Route through AsActorValueOwner() (runtime-relocated AVO offset 0xB0 SE / 0xB8 AE); a
        // direct player->GetActorValue()/ModActorValue() bakes in the compile-time offset (0xA8)
        // and crashes — same pitfall as the magicka hook above.
        auto* avo{ player->AsActorValueOwner() };
        const float currentStamina{ avo->GetActorValue(RE::ActorValue::kStamina) };
        if (drain > currentStamina) {
            drain = currentStamina;
        }
        if (drain > 0.0f) {
            avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -drain);
        }
    }

    // ---- Step 8: block stamina (cost-calc hook) --------------------------------------------
    //
    // Block stamina cost calculator — Address Library id 26430 (AE), RVA 0x4184d0.
    // Signature float(HitData*): RCX = HitData*. The block-cost consumer (id 38586) calls this
    // for a successfully blocked hit and applies the returned cost through the blocker's
    // ModActorValue behind a vanilla stamina>0 gate + cost>0 check, so the gate, the clamp at
    // zero, the depletion regen delay (Step 6 Fix 4, hooks SendActorValueUpdate) and the HUD
    // meter all stay consistent (hard condition 1). We replace the formula for blocked hits
    // only; every unresolvable case falls back to the original (vanilla) cost (hard cond. 5).
    //
    // FINAL formula (FINAL FORMULA SET item 3, supersedes the stale spec):
    //   cost = fStaminaBlock<Type>Base
    //          x (fStaminaBlockDmgMult x ((physicalDamage / (1 + percentBlocked))
    //                                     x (1 + weaponWeight / 100)))
    // BlockBase is MULTIPLICATIVE. The per-type base is chosen by what the BLOCKER blocks with:
    // shield -> ShieldBase, single weapon -> that type's base. Dual-wield / unarmed cannot block
    // (vanilla already prevents those; the fallback covers any surprise). physicalDamage /
    // percentBlocked come from the blocked hit; weaponWeight is the ATTACKER's weapon weight
    // (HitData::weapon; an arrow hit carries the bow). Settings are read live via GetFloat() so
    // the user can retune the GMSTs without a rebuild; negatives clamp to 0.
    using BlockCostCalcFn = float (*)(RE::HitData*);
    BlockCostCalcFn g_originalBlockCostCalc{ nullptr };

    float BlockCostCalc_Hook(RE::HitData* a_hitData)
    {
        if (!a_hitData) {
            return g_originalBlockCostCalc(a_hitData);
        }

        // Only a successfully blocked hit pays the block cost. The consumer is believed to call
        // this only for blocked hits, but Ghidra was unavailable to confirm the call sites, so
        // this flag check guarantees the spec's "successfully blocked" condition and degrades to
        // vanilla (never a crash) if the fn is ever reached for a non-blocked hit.
        if (!a_hitData->flags.any(RE::HitData::Flag::kBlocked)) {
            return g_originalBlockCostCalc(a_hitData);
        }

        // The blocker is the hit's target. Hold the NiPointer so the reference stays alive while
        // we read the blocker's equipment.
        auto blockerHandle{ a_hitData->target.get() };
        auto* blocker{ blockerHandle.get() };
        if (!blocker) {
            return g_originalBlockCostCalc(a_hitData);
        }

        // Detect what the blocker is blocking with (shield priority), mirroring the Step 4 bash
        // detection: shield in either hand -> ShieldBase; else main-hand weapon -> that type's base.
        RE::Setting* base{ nullptr };
        WeaponType   baseType{ WeaponType::kUnknown };

        // 1. Off-hand shield takes priority.
        if (auto* offHand{ blocker->GetEquippedObject(true) }; offHand && offHand->IsArmor()) {
            auto* armo{ static_cast<RE::TESObjectARMO*>(offHand) };
            if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                base     = g_blockBase[static_cast<std::size_t>(WeaponType::kShield)];
                baseType = WeaponType::kShield;
            }
        }

        // 2. Else main-hand shield.
        if (!base) {
            if (auto* mainHand{ blocker->GetEquippedObject(false) }; mainHand && mainHand->IsArmor()) {
                auto* armo{ static_cast<RE::TESObjectARMO*>(mainHand) };
                if (g_armorShield && armo->HasKeyword(g_armorShield)) {
                    base     = g_blockBase[static_cast<std::size_t>(WeaponType::kShield)];
                    baseType = WeaponType::kShield;
                }
            }
        }

        // 3. Else main-hand weapon.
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

        // 4. No usable base (unarmed / unknown weapon / missing GMST) -> vanilla fallback.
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

        // Equipment-load multiplier (Part B): scale the final block cost by carry weight.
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
    // The game only inserts a GMST into GameSettingCollection when its own code references that
    // name, so the custom fStamina* settings from Dragonsong.esp are absent at runtime. Insert
    // them (seeded from the ESP's values) before resolving, so the GetSetting lookups below find
    // them and console `setgs` keeps mutating the live value.
    EnsureStaminaSettings();

    // Stamina settings/keywords are resolved by name up front so they are available to every
    // per-action cost hook, independent of whether the magicka detour below installs.
    ResolveStaminaSettings();
#if DRAGONSONG_STAMINA_DEBUG
    LogResolvedStaminaState();
#endif

    // ---- Step 4: bash + power bash stamina (cost-calc hook + attack-gate wrapper) ----------
    // Installed BEFORE the magicka block so the magicka early-returns cannot block these hooks.
    // Each hook is independent: a missing id or a failed install logs one line and skips only
    // that hook — never crash, never block the other (rule 7 / hard condition 9).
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

    // ---- Step 6: bow draw + crossbow aim stamina drain (BSTimer::Update hook) ----------------
    // BSTimer::Update is the per-frame tick. Its Address Library ids differ between runtimes
    // (SE 66987 / AE 68244), matching CommonLibSSE's RELOCATION_ID(66987, 68244) in BSTimer.h,
    // so both are supplied; RelocationID picks the right one for the running game.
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

    // ---- Step 8: block stamina (cost-calc hook) --------------------------------------------
    // Installed BEFORE the magicka block so the magicka early-returns cannot block this hook.
    // Independent hook: a missing id or a failed install logs one line and skips only this hook.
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

    // ---- Step 7: spell-cast stamina (RequestCastImpl deny + SpellCast charge + Update held-charge) ----
    // Installed BEFORE the magicka block so the magicka early-returns cannot block these hooks.
    // Independent hooks: a missing id or a failed install logs one line and skips only that hook.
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

    // The cast-start deny (one-shot spells): RequestCastImpl is the real cast entry point the
    // castdriver calls (the magic menu never does), so skipping the original here refuses the cast
    // before SpellCast charges stamina. Independent: a missing id or a failed install logs one line
    // and only disables the deny (charges still work).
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

    // ---- Equipment-load: fresh equipped-weight calculator (Actor::CalcEquippedWeight) ---------
    // Resolved once at install so GetEquipmentLoadMultiplier() can force a fresh worn/equipped weight
    // instead of the stale cached value GetEquippedWeight() returns. Independent: a missing id just
    // falls back to the cached weight (the call site is null-guarded), never disabling the multiplier.
    constexpr std::uint32_t kCalcEquippedWeightSEId{ 37016 };
    constexpr std::uint32_t kCalcEquippedWeightAEId{ 38044 };
    if (const auto addr{ REL::RelocationID{ kCalcEquippedWeightSEId, kCalcEquippedWeightAEId }.address() }; addr != 0) {
        g_calcEquippedWeight = reinterpret_cast<CalcEquippedWeightFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (CalcEquippedWeight) not found for this game version; equipment load will use the cached weight.", kCalcEquippedWeightAEId);
    }
    // ---- Insufficient-stamina HUD message (ShowNotification, id 52933) ----------------------
    // Resolve the vanilla notification function once. Independent of the hooks above: a missing id
    // just disables the message (ShowInsufficientStaminaMessage() no-ops on a null pointer).
    constexpr std::uint32_t kShowNotificationId{ 52933 };
    if (const auto addr{ REL::RelocationID{ kShowNotificationId, kShowNotificationId }.address() }; addr != 0) {
        g_showNotification = reinterpret_cast<ShowNotificationFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (ShowNotification) not found for this game version; insufficient-stamina message disabled.", kShowNotificationId);
    }

    // ---- Draw/aim interrupt on stamina depletion (v5) ---------------------------------------
    // Resolve PlayerControls::sub (id 42350), the exact function the R-key tail-calls to lower a
    // bow mid-draw. Independent: a missing id just disables the interrupt (the call is null-guarded).
    constexpr std::uint32_t kPlayerControlsSubId{ 42350 };
    if (const auto addr{ REL::RelocationID{ kPlayerControlsSubId, kPlayerControlsSubId }.address() }; addr != 0) {
        g_playerControlsSub = reinterpret_cast<PlayerControlsSubFn>(addr);
        // Detour the dispatcher to deny the voluntary sneak re-entry (posture lever) below the
        // sneak-walk cost. The gate allows the existing callers (bow draw actionID 0x34, force-
        // unsneak with IsSneaking()==true); see PlayerControlsSub_Hook. A failed install only
        // disables the re-entry deny; the draw interrupt still uses g_playerControlsSub.
        if (InstallDetour(addr, &PlayerControlsSub_Hook, g_originalPlayerControlsSub)) {
            logger::info("Dragonsong: sneak re-entry deny hook installed (id {}).", kPlayerControlsSubId);
        } else {
            logger::error("Dragonsong: failed to install the sneak re-entry deny hook (id {}); re-entry deny disabled.", kPlayerControlsSubId);
        }
    } else {
        logger::error("Dragonsong: Address Library id {} (PlayerControls::sub) not found for this game version; draw interrupt disabled.", kPlayerControlsSubId);
    }

    // ---- Power-attack context for entry 27 (id 38574) ---------------------------------------
    // Resolve the context getter that kModPowerAttackStamina (entry 27) perk handlers receive.
    // Independent: a missing id just disables entry 27 (the entry-27 call is null-guarded).
    constexpr std::uint32_t kGetPowerAttackContextId{ 38574 };
    if (const auto addr{ REL::RelocationID{ kGetPowerAttackContextId, kGetPowerAttackContextId }.address() }; addr != 0) {
        g_getPowerAttackContext = reinterpret_cast<GetPowerAttackContextFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (power-attack context) not found for this game version; entry 27 disabled.", kGetPowerAttackContextId);
    }

    // ---- Movement stamina: sneak deny + jump deny (manual signatures) -----------------------
    // Installed BEFORE the magicka block so the magicka early-returns cannot block these hooks.
    // Independent: a missing id or a failed install logs one line and skips only that hook.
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

    // ---- Force-unsneak movement-input reset (FUN_14067fac0, id 37592) -----------------------
    // Resolved once; called with the actor as the final step of the vanilla force-exit sequence
    // when stamina runs out mid-sneak. Independent: a missing id only skips the movement reset.
    constexpr std::uint32_t kMovementInputResetId{ 37592 };
    if (const auto addr{ REL::RelocationID{ kMovementInputResetId, kMovementInputResetId }.address() }; addr != 0) {
        g_movementInputReset = reinterpret_cast<MovementInputResetFn>(addr);
    } else {
        logger::error("Dragonsong: Address Library id {} (movement-input reset) not found for this game version; force-unsneak movement reset disabled.", kMovementInputResetId);
    }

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