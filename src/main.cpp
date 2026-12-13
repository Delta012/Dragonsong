#include "MovementTypeReplacement.h"

void Listener(SKSE::MessagingInterface::Message* message) noexcept
{
    if (message->type == SKSE::MessagingInterface::kDataLoaded) {
        InstallMovementTypeReplacement();
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    REL::Module::reset();
    Init(skse);
    const auto plugin{ SKSE::PluginDeclaration::GetSingleton() };
    const auto name{ plugin->GetName() };
    const auto version{ plugin->GetVersion() };
    logger::init();
    logger::info("{} {} loaded.", name, version);
    if (const auto messaging{ SKSE::GetMessagingInterface() }; !messaging->RegisterListener(Listener)) {
        return false;
    }
    return true;
}