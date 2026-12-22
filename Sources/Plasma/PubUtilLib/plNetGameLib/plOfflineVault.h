#pragma once
#include "plNglAuth.h"
#include "pnNetProtocol/pnNpCommon.h"
#include <filesystem>
#include <map>

namespace plOffline {
    struct Vault {
        using Node = hsRef<NetVaultNode>;
        std::map<unsigned, Node> nodes;
        std::vector<NetVaultNodeRef> refs;
        std::filesystem::path path;
        unsigned next = 1000, active = 0;
        plUUID account;
        bool worldDirty = false;
        void FlushWorld();
        bool Open(const std::filesystem::path& file);
        ENetError Save();
        Node Create(unsigned type, unsigned parent = 0, NetVaultNode* source = nullptr);
        unsigned Folder(unsigned parent, int kind, unsigned type);
        void Add(unsigned parent, unsigned child, unsigned owner = 0);
        void Remove(unsigned parent, unsigned child);
        void Delete(unsigned id);
        std::vector<NetVaultNodeRef> Tree(unsigned root) const;
        std::vector<NetCliAuthPlayerInfo> Players() const;
        NetCliAuthPlayerInfo Player(const ST::string& name, const ST::string& shape);
        Node Age(const ST::string& file, plUUID guid, const ST::string& name,
                 const ST::string& user = {}, const ST::string& desc = {},
                 const plUUID& parent = {}, unsigned sequence = 0, unsigned language = 0);
    };
    extern Vault vault;
}
