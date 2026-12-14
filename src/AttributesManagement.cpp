#include "AttributesManagement.h"

#include "DetourUtil.h"

namespace
{
    // Actor::SendActorValueUpdate — Address Library id 38470.
    constexpr std::uint32_t kSendActorValueUpdateId{ 38470 };

    using SendActorValueUpdateFn = void (*)(RE::Actor*, RE::ActorValue, std::uint32_t, float, std::uint64_t) noexcept;
    SendActorValueUpdateFn g_originalSendActorValueUpdate{ nullptr };

    float g_magickaRegenDelayMax{ 0.0f };

    void SendActorValueUpdate_Hook(RE::Actor* a_actor, RE::ActorValue a_actorValue, std::uint32_t a_param3, float a_delta, std::uint64_t a_param5) noexcept
    {
        // Call the original first so our fMagickaRegenDelayMax write lands last and wins.
        g_originalSendActorValueUpdate(a_actor, a_actorValue, a_param3, a_delta, a_param5);

        if (a_actorValue == RE::ActorValue::kMagicka && a_delta < 0.0f) {
            // AsActorValueOwner() uses the runtime-relocated AVO offset; a direct GetActorValue()
            // would bake in the compile-time offset (0xA8) and crash.
            if (a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kMagicka) <= 0.0f) {
                a_actor->UpdateRegenDelay(RE::ActorValue::kMagicka, g_magickaRegenDelayMax);

                // This hook fires for every actor; the HUD meter is the player's, so guard to the player.
                if (a_actor == RE::PlayerCharacter::GetSingleton()) {
                    RE::FlashHUDMeter(RE::ActorValue::kMagicka);
                }
            }
        }
    }
}

void InstallAttributesManagement()
{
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