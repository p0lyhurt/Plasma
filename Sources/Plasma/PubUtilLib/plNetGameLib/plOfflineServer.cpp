#include "plOfflineServer.h"
#include "plOfflineVault.h"
#include "plVault/plVaultConstants.h"
#include "plVault/plVaultNodeAccess.h"

#include <algorithm>
#include <ctime>
#include <chrono>
#include <deque>
#include <fstream>
#include <set>

namespace plOffline {
using namespace plVault;
Vault vault;
static std::deque<std::function<void()>> pending;

void Post(std::function<void()> callback)
{
    pending.emplace_back(std::move(callback));
}

void Update()
{
    // Batch physics changes; links and shutdown flush unconditionally.
    using Clock = std::chrono::steady_clock;
    static auto nextFlush = Clock::now();
    if (vault.worldDirty && Clock::now() >= nextFlush) {
        vault.FlushWorld();
        nextFlush = Clock::now() + std::chrono::seconds(1);
    }
    // Blocking vault calls pump NetClientUpdate recursively.
    while (!pending.empty()) {
        auto callback = std::move(pending.front());
        pending.pop_front();
        callback();
    }
}

static constexpr uint32_t kVersion = 0x31565255; // URV1

bool Vault::Open(const std::filesystem::path& file)
{
    path = file;
    try {
        std::filesystem::create_directories(path.parent_path());
        if (!std::filesystem::exists(path)) {
            account = plUUID::Generate();
            auto system = Create(kNodeType_System);
            Folder(system->GetNodeId(), kGlobalInboxFolder, kNodeType_Folder);
            return Save() == kNetSuccess;
        }
        std::ifstream in(path, std::ios::binary);
        in.exceptions(std::ios::failbit | std::ios::badbit);
        auto read = [&]() {
            uint32_t value;
            in.read(reinterpret_cast<char*>(&value), sizeof(value));
            return value;
        };
        if (read() != kVersion)
            return false;
        next = read();
        for (auto count = read(); count; --count) {
            auto size = read();
            if (!size || size > 16 * 1024 * 1024)
                return false;
            std::vector<uint8_t> data(size);
            in.read(reinterpret_cast<char*>(data.data()), size);
            Node node(new NetVaultNode, hsStealRef);
            if (!node->Read(data.data(), size) || node->GetNodeId() >= next ||
                !nodes.emplace(node->GetNodeId(), node).second)
                return false;
        }
        if (!nodes.count(1000) || nodes.at(1000)->GetNodeType() != kNodeType_System)
            return false;
        account = nodes.at(1000)->GetCreatorAcct();
        for (auto count = read(); count; --count) {
            NetVaultNodeRef ref{read(), read(), read(), read() != 0};
            if (!nodes.count(ref.parentId) || !nodes.count(ref.childId))
                return false;
            refs.push_back(ref);
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void Vault::FlushWorld()
{
    if (worldDirty && Save() != kNetSuccess)
        hsStatusMessage("Offline world save failed; will retry.");
}

ENetError Vault::Save()
{
    try {
        auto temp = path;
        temp += ".tmp";
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        auto write = [&](uint32_t value) {
            out.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        write(kVersion);
        write(next);
        write(static_cast<uint32_t>(nodes.size()));
        for (auto& [id, node] : nodes) {
            std::vector<uint8_t> data;
            node->Write(&data, NetVaultNode::kClearDirty);
            write(static_cast<uint32_t>(data.size()));
            out.write(reinterpret_cast<const char*>(data.data()), data.size());
        }
        write(static_cast<uint32_t>(refs.size()));
        for (auto& ref : refs) {
            write(ref.parentId);
            write(ref.childId);
            write(ref.ownerId);
            write(ref.seen);
        }
        out.close();
        std::filesystem::rename(temp, path);
        worldDirty = false;
        return kNetSuccess;
    } catch (const std::exception&) {
        return kNetErrInternalError;
    }
}

void Vault::Add(unsigned parent, unsigned child, unsigned owner)
{
    for (auto& ref : refs)
        if (ref.parentId == parent && ref.childId == child)
            return;
    refs.push_back({parent, child, owner, false});
}

void Vault::Remove(unsigned parent, unsigned child)
{
    refs.erase(std::remove_if(refs.begin(), refs.end(), [=](auto& ref) {
        return ref.parentId == parent && ref.childId == child;
    }), refs.end());
}

void Vault::Delete(unsigned id)
{
    refs.erase(std::remove_if(refs.begin(), refs.end(), [=](auto& ref) {
        return ref.parentId == id || ref.childId == id;
    }), refs.end());
    nodes.erase(id);
}

std::vector<NetVaultNodeRef> Vault::Tree(unsigned root) const
{
    std::vector<NetVaultNodeRef> result;
    std::set<unsigned> visited;
    std::vector<unsigned> todo{root};
    while (!todo.empty()) {
        unsigned id = todo.back();
        todo.pop_back();
        if (!visited.insert(id).second)
            continue;
        for (auto& ref : refs) {
            if (ref.parentId == id) {
                result.push_back(ref);
                todo.push_back(ref.childId);
            }
        }
    }
    return result;
}

Vault::Node Vault::Create(unsigned type, unsigned parent, NetVaultNode* source)
{
    Node node(new NetVaultNode, hsStealRef);
    if (source)
        node->CopyFrom(source);
    node->SetNodeId(next++);
    node->SetNodeType(type);
    node->SetCreatorAcct(account);
    node->SetCreatorId(active);
    node->SetCreateTime(static_cast<uint32_t>(std::time(nullptr)));
    node->SetModifyTime(node->GetCreateTime());
    nodes.emplace(node->GetNodeId(), node);
    if (parent)
        Add(parent, node->GetNodeId());
    return node;
}

unsigned Vault::Folder(unsigned parent, int kind, unsigned type)
{
    auto node = Create(type, parent);
    node->SetInt32_1(kind);
    return node->GetNodeId();
}

// MOSS postgresql/moss.sql createage and createplayer define the folder layout.
Vault::Node Vault::Age(const ST::string& file, plUUID guid, const ST::string& name,
                       const ST::string& user, const ST::string& desc,
                       const plUUID& parent, unsigned sequence, unsigned language)
{
    for (auto& [id, node] : nodes) {
        if (node->GetNodeType() == kNodeType_AgeInfo && node->GetString64_2() == file &&
            (guid ? node->GetUuid_1() == guid :
             nodes.count(node->GetUInt32_1()) && nodes.at(node->GetUInt32_1())->GetCreatorId() == active &&
             node->GetUuid_2() == parent))
            return node;
    }
    if (!guid)
        guid = plUUID::Generate();
    auto age = Create(kNodeType_VNodeMgrAge);
    unsigned root = age->GetNodeId();
    age->SetUuid_1(guid);
    age->SetUuid_2(parent);
    age->SetString64_1(file);
    Add(root, 1000);
    Folder(root, kAgeDevicesFolder, kNodeType_Folder);
    Folder(root, kChronicleFolder, kNodeType_Folder);
    Folder(root, kSubAgesFolder, kNodeType_AgeInfoList);
    Folder(root, kPeopleIKnowAboutFolder, kNodeType_PlayerInfoList);
    auto info = Create(kNodeType_AgeInfo, root);
    // Plasma identifies the current AgeInfo by its creator (the Age root).
    info->SetCreatorId(root);
    info->SetCreatorAcct(guid);
    unsigned id = info->GetNodeId();
    VaultAgeInfoNode access(info.Get());
    access.SetAgeId(root);
    access.SetAgeFilename(file);
    access.SetAgeInstanceGuid(guid);
    access.SetParentAgeInstanceGuid(parent);
    access.SetAgeInstanceName(name.empty() ? file : name);
    access.SetAgeUserDefinedName(user);
    access.SetAgeDescription(desc);
    access.SetAgeSequenceNumber(sequence);
    access.SetAgeLanguage(language);
    access.SetIsPublic(0);
    Folder(id, kCanVisitFolder, kNodeType_PlayerInfoList);
    Folder(id, kAgeOwnersFolder, kNodeType_PlayerInfoList);
    Folder(id, kChildAgesFolder, kNodeType_AgeInfoList);
    auto state = Create(kNodeType_SDL, id);
    VaultSDLNode sdl(state.Get());
    state->SetCreatorId(root);
    state->SetCreatorAcct(guid);
    sdl.SetSDLName(file);
    // plVault initializes missing SDL data from local descriptors on fetch.
    return info;
}

static NetCliAuthPlayerInfo Describe(NetVaultNode* node)
{
    NetCliAuthPlayerInfo info;
    info.playerInt = node->GetNodeId();
    info.playerName = node->GetIString64_1();
    info.avatarShape = node->GetString64_1();
    info.explorer = 1;
    return info;
}

std::vector<NetCliAuthPlayerInfo> Vault::Players() const
{
    std::vector<NetCliAuthPlayerInfo> players;
    for (auto& [id, node] : nodes)
        if (node->GetNodeType() == kNodeType_VNodeMgrPlayer)
            players.push_back(Describe(node.Get()));
    return players;
}

NetCliAuthPlayerInfo Vault::Player(const ST::string& name, const ST::string& shape)
{
    auto player = Create(kNodeType_VNodeMgrPlayer);
    unsigned previous = active;
    active = player->GetNodeId();
    player->SetCreatorId(active);
    player->SetUuid_1(account);
    player->SetIString64_1(name);
    player->SetString64_1(shape);
    player->SetInt32_2(1);
    auto info = Create(kNodeType_PlayerInfo, active);
    info->SetUInt32_1(active);
    info->SetIString64_1(name);
    Add(active, 1000);
    for (int kind : {kInboxFolder, kChronicleFolder, kAvatarOutfitFolder, kAvatarClosetFolder,
                     kAgeJournalsFolder, kPlayerInviteFolder})
        Folder(active, kind, kNodeType_Folder);
    for (int kind : {kBuddyListFolder, kIgnoreListFolder, kPeopleIKnowAboutFolder})
        Folder(active, kind, kNodeType_PlayerInfoList);
    Folder(active, kAgesICanVisitFolder, kNodeType_AgeInfoList);
    unsigned owned = Folder(active, kAgesIOwnFolder, kNodeType_AgeInfoList);
    auto addBook = [&](Node instance, bool owner) {
        auto link = Create(kNodeType_AgeLink, owned);
        constexpr char spawn[] = "Default:LinkInPointDefault:;";
        link->SetBlob_1(reinterpret_cast<const uint8_t*>(spawn), sizeof(spawn) - 1);
        link->SetInt32_1(0);
        Add(link->GetNodeId(), instance->GetNodeId(), active);
        if (owner) {
            for (auto ref : Tree(instance->GetNodeId())) {
                auto folder = nodes.at(ref.childId);
                if (folder->GetNodeType() == kNodeType_PlayerInfoList && folder->GetInt32_1() == kAgeOwnersFolder)
                    Add(ref.childId, info->GetNodeId(), active);
            }
        }
    };
    auto home = Age("Personal", plUUID::Generate(), "Relto", name + "'s", name + "'s Relto");
    addBook(home, true);
    Add(home->GetUInt32_1(), owned, active);
    addBook(Age("Neighborhood", plUUID::Generate(), "Bevin"), true);
    addBook(Age("city", plUUID::Generate(), "Ae'gura"), false);
    active = previous;
    return Describe(player.Get());
}
} // namespace plOffline
