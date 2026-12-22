#include "plOfflineState.h"

#include <algorithm>
#include "hsStream.h"
#include "plNetMessage/plNetMessage.h"
#include "plSDL/plSDL.h"
#include "plVault/plVaultConstants.h"
#include "plVault/plVaultNodeAccess.h"

namespace plOffline {
bool IsObjectState(const NetVaultNode& node)
{
    // Vault SDL reserves Blob_1 for a record. Only these unlinked, internal
    // nodes use Blob_2 for a serialized UOID. This keeps URV1 saves readable.
    return node.GetNodeType() == plVault::kNodeType_SDL && !node.GetBlob_2().empty();
}

static NetVaultNode* ObjectState(Vault& db, unsigned root, const plUoid& key, const ST::string& name)
{
    hsRAMStream stream;
    key.Write(&stream);
    const auto* bytes = static_cast<const uint8_t*>(stream.GetData());
    for (auto& [id, node] : db.nodes) {
        if (node->GetCreatorId() != root || !IsObjectState(*node) || node->GetString64_1() != name)
            continue;
        const auto& saved = node->GetBlob_2();
        if (saved.size() == stream.GetEOF() && std::equal(saved.begin(), saved.end(), bytes))
            return node.Get();
    }
    auto node = db.Create(plVault::kNodeType_SDL);
    node->SetCreatorId(root);
    node->SetString64_1(name);
    node->SetBlob_2(bytes, stream.GetEOF());
    return node.Get();
}

bool StoreState(Vault& db, unsigned root, NetVaultNode* ageSDL, plNetMsgSDLState& message)
{
    const auto& key = message.ObjectInfo()->GetUoid();
    if (!root || !key.IsValid() || key.IsClone() || message.IsAvatarState() ||
        message.IsInitialState() || !message.PersistOnServer())
        return false;

    auto* data = message.StreamInfo();
    hsReadOnlyStream stream(data->GetStreamLen(), data->GetStreamBuf());
    ST::string name;
    int version;
    if (!plStateDataRecord::ReadStreamHeader(&stream, &name, &version))
        return false;
    auto* desc = plSDLMgr::GetInstance()->FindDescriptor(name, version);
    if (!desc)
        return false;
    plStateDataRecord delta(desc);
    if (!delta.Read(&stream, 0, plSDL::kMakeDirty) || !delta.IsUsed() ||
        (delta.GetFlags() & plStateDataRecord::kVolatile))
        return false;

    bool age = key.GetObjectName() == plSDL::kAgeSDLObjectName;
    auto* node = age ? ageSDL : ObjectState(db, root, key, name);
    if (!node || node->GetString64_1().compare_i(name) != 0)
        return false;

    // Like MOSS GameState, merge only fields present in this packet. A
    // later lever change must not reset an earlier change to a door.
    VaultSDLNode sdl(node);
    plStateDataRecord merged(name);
    if (!sdl.GetSDLData().empty() && !sdl.GetStateDataRecord(&merged))
        return false;
    if (merged.GetDescriptor() != delta.GetDescriptor())
        return false;
    merged.UpdateFrom(delta);
    sdl.SetStateDataRecord(&merged, plSDL::kDontWriteDirtyFlag | plSDL::kSkipNotificationInfo);
    if (!age)
        db.worldDirty = true;
    return true;
}

unsigned ReplayState(const Vault& db, unsigned root, NetVaultNode* ageSDL,
                     const plUoid& hook, const std::function<void(plNetMsgSDLState*)>& deliver)
{
    unsigned count = 0;
    auto send = [&](NetVaultNode* node, const plUoid& key) {
        if (!key.IsValid() || key.IsClone())
            return;
        VaultSDLNode sdl(node);
        plStateDataRecord state;
        if (!sdl.GetStateDataRecord(&state) || !state.IsUsed() ||
            (state.GetFlags() & plStateDataRecord::kVolatile))
            return;
        hsRef<plNetMsgSDLState> msg(state.PrepNetMsg(0, plSDL::kSkipNotificationInfo), hsStealRef);
        msg->ObjectInfo()->SetUoid(key);
        msg->SetIsInitialState(true);
        deliver(msg.Get());
        ++count;
    };
    if (root && ageSDL && !ageSDL->GetBlob_1().empty())
        send(ageSDL, hook);
    for (auto& [id, node] : db.nodes) {
        if (!root || node->GetCreatorId() != root || !IsObjectState(*node))
            continue;
        const auto& bytes = node->GetBlob_2();
        hsReadOnlyStream stream(static_cast<uint32_t>(bytes.size()), bytes.data());
        plUoid key;
        key.Read(&stream);
        send(node.Get(), key);
    }
    return count;
}
} // namespace plOffline
