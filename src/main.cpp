#include "AttributesManagement.h"
#include "MovementTypeReplacement.h"

constexpr std::size_t kTrampolineSize{ 2048 };

void Listener(SKSE::MessagingInterface::Message* message) noexcept
{
    if (message->type == SKSE::MessagingInterface::kDataLoaded) {
        InstallMovementTypeReplacement();
        InstallAttributesManagement();
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    REL::Module::reset();
    Init(skse, SKSE::InitInfo{ .trampoline = true, .trampolineSize = kTrampolineSize });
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