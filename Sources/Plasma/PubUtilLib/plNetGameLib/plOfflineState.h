#pragma once

#include "plOfflineVault.h"

class plNetMsgSDLState;
class plUoid;

namespace plOffline {
    // Age SDL belongs to the live vault cache. Per-object records are private
    // to the game server and never appear in the player's vault graph.
    bool IsObjectState(const NetVaultNode& node);
    bool StoreState(Vault& db, unsigned root, NetVaultNode* ageSDL, plNetMsgSDLState& message);
    unsigned ReplayState(const Vault& db, unsigned root, NetVaultNode* ageSDL,
                         const plUoid& hook, const std::function<void(plNetMsgSDLState*)>& deliver);
}
