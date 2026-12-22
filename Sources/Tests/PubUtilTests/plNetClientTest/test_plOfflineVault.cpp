#include <gtest/gtest.h>
#include <fstream>
#include "hsStream.h"
#include "plNetGameLib/plOfflineState.h"
#include "plNetMessage/plNetMessage.h"
#include "plNetCommon/plSpawnPointInfo.h"
#include "plSDL/plSDL.h"
#include "plVault/plVaultNodeAccess.h"
#include "plNetGameLib/plOfflineVault.h"
#include "plNetGameLib/plOfflineServer.h"
#include "plVault/plVaultConstants.h"

namespace {
struct OfflineVaultTest : testing::Test {
    std::filesystem::path file = std::filesystem::temp_directory_path() /
        (std::string(plUUID::Generate().AsString().c_str()) + ".vault");

    void TearDown() override
    {
        std::filesystem::remove(file);
    }
};

TEST_F(OfflineVaultTest, AvatarAndPrivateAgeSurviveRestart)
{
    plOffline::Vault db;
    ASSERT_TRUE(db.Open(file));
    EXPECT_TRUE(db.Players().empty());
    auto first = db.Player("One", "Female");
    auto second = db.Player("Two", "Male");
    db.active = first.playerInt;
    auto home = db.Age("Personal", {}, "Relto");
    EXPECT_EQ(home->GetUInt32_1(), home->GetCreatorId());
    auto cleft = db.Age("Cleft", {}, "Cleft");
    auto outfit = db.Create(plVault::kNodeType_SDL, first.playerInt);
    const uint8_t bytes[] = {1, 0, 3};
    outfit->SetBlob_1(bytes, sizeof(bytes));
    db.active = second.playerInt;
    ASSERT_NE(home->GetUuid_1(), db.Age("Personal", {}, "Relto")->GetUuid_1());
    ASSERT_EQ(kNetSuccess, db.Save());

    plOffline::Vault loaded;
    ASSERT_TRUE(loaded.Open(file));
    EXPECT_EQ(db.account, loaded.account);
    ASSERT_EQ(2u, loaded.Players().size());
    EXPECT_EQ(first.avatarShape, loaded.Players().front().avatarShape);
    loaded.active = first.playerInt;
    EXPECT_EQ(cleft->GetUuid_1(), loaded.Age("Cleft", {}, "Cleft")->GetUuid_1());
    EXPECT_EQ(home->GetUuid_1(), loaded.Age("Personal", {}, "Relto")->GetUuid_1());
    EXPECT_EQ(outfit->GetBlob_1(), loaded.nodes.at(outfit->GetNodeId())->GetBlob_1());
    EXPECT_EQ(db.Tree(first.playerInt).size(), loaded.Tree(first.playerInt).size());
    loaded.Delete(second.playerInt);
    ASSERT_EQ(kNetSuccess, loaded.Save());

    plOffline::Vault again;
    ASSERT_TRUE(again.Open(file));
    ASSERT_EQ(1u, again.Players().size());
    EXPECT_EQ(first.playerInt, again.Players().front().playerInt);
}

TEST_F(OfflineVaultTest, TruncationDoesNotResetAccount)
{
    std::ofstream(file, std::ios::binary) << "URV1";
    plOffline::Vault db;
    EXPECT_FALSE(db.Open(file));
    EXPECT_EQ(4u, std::filesystem::file_size(file));
}

class OfflineStateTest : public OfflineVaultTest {
protected:
    hsRAMStream original;
    bool wasOffline = plOffline::enabled;
    plOffline::Vault db;
    plUoid hook{plLocation::MakeNormal(120), 1, plSDL::kAgeSDLObjectName};
    plUoid door{plLocation::MakeNormal(121), 1, "Door"};
    unsigned root = 0, stateId = 0;

    void SetUp() override
    {
        plOffline::enabled = true;
        auto* mgr = plSDLMgr::GetInstance();
        mgr->Write(&original);
        plStateDescriptor desc;
        desc.SetName("TestAge");
        desc.SetVersion(1);
        for (auto name : {"Switch", "Page"}) {
            auto* var = new plSimpleVarDescriptor;
            desc.AddVar(var);
            var->SetName(name);
            var->SetCount(1);
            ASSERT_TRUE(var->SetType("int"));
            var->SetDefault("0");
        }
        hsRAMStream stream;
        stream.WriteLE16(uint16_t{1});
        desc.Write(&stream);
        stream.Rewind();
        mgr->Read(&stream);
        ASSERT_NE(nullptr, mgr->FindDescriptor("TestAge", 1));
        ASSERT_TRUE(db.Open(file));
        db.active = db.Player("One", "Female").playerInt;
        auto age = db.Age("TestAge", {}, "TestAge");
        root = age->GetUInt32_1();
        for (auto ref : db.Tree(age->GetNodeId()))
            if (db.nodes.at(ref.childId)->GetNodeType() == plVault::kNodeType_SDL)
                stateId = ref.childId;
        ASSERT_NE(0u, stateId);
    }

    void TearDown() override
    {
        plOffline::ageVaultChanged = nullptr;
        original.Rewind();
        plSDLMgr::GetInstance()->Read(&original);
        plOffline::enabled = wasOffline;
        OfflineVaultTest::TearDown();
    }

    hsRef<plNetMsgSDLState> Packet(const plUoid& key, int field, int value, bool transient = false)
    {
        plStateDataRecord delta("TestAge");
        EXPECT_TRUE(delta.GetVar(field)->Set(value));
        if (transient)
            delta.SetFlags(plStateDataRecord::kVolatile);
        hsRef<plNetMsgSDLState> msg(delta.PrepNetMsg(0, plSDL::kDirtyOnly | plSDL::kBroadcast), hsStealRef);
        msg->ObjectInfo()->SetUoid(key);
        return msg;
    }

    bool Store(plNetMsgSDLState* msg)
    {
        return plOffline::StoreState(db, root, db.nodes.at(stateId).Get(), *msg);
    }
};

TEST_F(OfflineStateTest, MergeAndReplayAfterRelinkAndRestart)
{
    ASSERT_TRUE(Store(Packet(hook, 0, 7).Get()));
    plStateDataRecord page("TestAge");
    ASSERT_TRUE(page.GetVar(1)->Set(12));
    VaultSDLNode(db.nodes.at(stateId)).SetStateDataRecord(&page, plSDL::kDirtyOnly);
    ASSERT_TRUE(Store(Packet(door, 0, 4).Get()));
    ASSERT_TRUE(Store(Packet(door, 1, 8).Get()));
    ASSERT_TRUE(Store(Packet(door, 0, 0).Get()));
    db.FlushWorld();
    ASSERT_FALSE(db.worldDirty);
    plOffline::Vault reopened;
    ASSERT_TRUE(reopened.Open(file));
    auto other = reopened.Age("TestAge", plUUID::Generate(), "TestAge");
    EXPECT_EQ(0u, plOffline::ReplayState(reopened, other->GetUInt32_1(), nullptr, hook,
                                         [](auto*) { ADD_FAILURE(); }));
    auto check = [&](plNetMsgSDLState* msg) {
        EXPECT_TRUE(msg->IsInitialState());
        auto* data = msg->StreamInfo();
        hsReadOnlyStream input(data->GetStreamLen(), data->GetStreamBuf());
        ST::string name;
        int version;
        ASSERT_TRUE(plStateDataRecord::ReadStreamHeader(&input, &name, &version));
        plStateDataRecord result(name, version);
        ASSERT_TRUE(result.Read(&input, 0, plSDL::kMakeDirty));
        int first = -1, second = -1;
        ASSERT_TRUE(result.GetVar(0)->Get(&first));
        ASSERT_TRUE(result.GetVar(1)->Get(&second));
        bool age = msg->ObjectInfo()->GetUoid() == hook;
        EXPECT_TRUE(age || msg->ObjectInfo()->GetUoid() == door);
        EXPECT_EQ(age ? 7 : 0, first);
        EXPECT_EQ(age ? 12 : 8, second);
    };
    EXPECT_EQ(2u, plOffline::ReplayState(reopened, root, reopened.nodes.at(stateId).Get(), hook, check));
}

#ifndef PLASMA_EXTERNAL_RELEASE
TEST_F(OfflineStateTest, ReltoPageAndTotemSurviveSeparateUpdates)
{
    auto* mgr = plSDLMgr::GetInstance();
    auto oldDir = mgr->GetSDLDir();
    auto dir = std::filesystem::path(__FILE__).parent_path();
    for (int i = 0; i < 4; ++i)
        dir = dir.parent_path();
    mgr->SetSDLDir((dir / "Scripts" / "SDL").u8string().c_str());
    bool initialized = mgr->Init();
    mgr->SetSDLDir(oldDir);
    ASSERT_TRUE(initialized);
    auto home = db.Age("Personal", {}, "Relto");
    auto homeId = home->GetUInt32_1();
    unsigned saved = 0;
    for (auto ref : db.Tree(home->GetNodeId()))
        if (db.nodes.at(ref.childId)->GetNodeType() == plVault::kNodeType_SDL)
            saved = ref.childId;
    ASSERT_NE(0u, saved);
    auto node = db.nodes.at(saved);
    VaultSDLNode sdl(node);
    sdl.InitStateDataRecord("Personal");
    plStateDataRecord page("Personal");
    ASSERT_TRUE(page.FindVar("YeeshaPage1")->Set(uint8_t{1}));
    sdl.SetStateDataRecord(&page, plSDL::kDirtyOnly | plSDL::kTimeStampOnRead);

    unsigned changes = 0;
    plOffline::ageVaultChanged = [&](unsigned id, const plStateDataRecord& delta) {
        EXPECT_EQ(saved, id);
        EXPECT_TRUE(delta.FindVar("TeledahnPoleState")->IsDirty());
        EXPECT_FALSE(delta.FindVar("YeeshaPage1")->IsDirty());
        ++changes;
    };
    plStateDataRecord pole;
    ASSERT_TRUE(sdl.GetStateDataRecord(&pole, plSDL::kKeepDirty));
    ASSERT_TRUE(pole.FindVar("TeledahnPoleState")->Set(uint8_t{1}));
    sdl.SetStateDataRecord(&pole, plSDL::kDirtyOnly | plSDL::kTimeStampOnRead);
    EXPECT_EQ(1u, changes);

    plStateDataRecord totem("Personal");
    ASSERT_TRUE(totem.FindVar("psnlCleftTotemOpen")->Set(true));
    hsRef<plNetMsgSDLState> packet(totem.PrepNetMsg(0, plSDL::kDirtyOnly | plSDL::kTimeStampOnRead), hsStealRef);
    packet->ObjectInfo()->SetUoid(hook);
    ASSERT_TRUE(plOffline::StoreState(db, homeId, node.Get(), *packet));
    EXPECT_EQ(1u, changes); // ordinary synchronized state must not echo
    plOffline::ageVaultChanged = nullptr;
    ASSERT_EQ(kNetSuccess, db.Save());

    plOffline::Vault loaded;
    ASSERT_TRUE(loaded.Open(file));
    plStateDataRecord restored;
    ASSERT_TRUE(VaultSDLNode(loaded.nodes.at(saved)).GetStateDataRecord(&restored));
    uint8_t pageValue = 0;
    bool open = false;
    ASSERT_TRUE(restored.FindVar("YeeshaPage1")->Get(&pageValue));
    ASSERT_TRUE(restored.FindVar("psnlCleftTotemOpen")->Get(&open));
    EXPECT_EQ(1, pageValue);
    EXPECT_TRUE(open);
}
#endif

TEST_F(OfflineStateTest, IgnoreTransientAndAvatarUpdates)
{
    auto msg = Packet(door, 0, 1);
    msg->SetPersistOnServer(false);
    EXPECT_FALSE(Store(msg.Get()));
    msg->SetPersistOnServer(true);
    msg->SetIsAvatarState(true);
    EXPECT_FALSE(Store(msg.Get()));
    EXPECT_FALSE(Store(Packet(door, 0, 1, true).Get()));
    door.SetClone(23, 2);
    EXPECT_FALSE(Store(Packet(door, 0, 1).Get()));
    EXPECT_FALSE(db.worldDirty);
}

TEST_F(OfflineVaultTest, JourneyChroniclesArePrivateAndKeepChildEntries)
{
    plOffline::Vault db;
    ASSERT_TRUE(db.Open(file));
    auto one = db.Player("One", "Female");
    auto two = db.Player("Two", "Male");
    unsigned folder = 0, book = 0;
    for (auto ref : db.Tree(one.playerInt)) {
        auto node = db.nodes.at(ref.childId);
        if (node->GetNodeType() == plVault::kNodeType_AgeInfo && node->GetString64_2() == "Personal")
            book = ref.parentId;
        if (ref.parentId == one.playerInt && node->GetNodeType() == plVault::kNodeType_Folder &&
            node->GetInt32_1() == plVault::kChronicleFolder)
            folder = ref.childId;
    }
    ASSERT_NE(0u, folder);
    ASSERT_NE(0u, book);
    plSpawnPointInfo cloth("JCSavePoint", "LinkInPointCloth");
    cloth.SetCameraStack("Cam1~Cam2");
    VaultAgeLinkNode(db.nodes.at(book)).AddSpawnPoint(cloth);
    auto entry = db.Create(plVault::kNodeType_Chronicle, folder);
    VaultChronicleNode(entry).SetEntryName("JourneyClothProgress");
    auto child = db.Create(plVault::kNodeType_Chronicle, entry->GetNodeId());
    VaultChronicleNode(child).SetEntryName("Teledahn");
    VaultChronicleNode(child).SetEntryValue("abc");
    ASSERT_EQ(kNetSuccess, db.Save());
    plOffline::Vault loaded;
    ASSERT_TRUE(loaded.Open(file));
    plSpawnPointVec points;
    VaultAgeLinkNode(loaded.nodes.at(book)).GetSpawnPoints(&points);
    ASSERT_EQ(2u, points.size());
    EXPECT_EQ(ST_LITERAL("JCSavePoint"), points.back().GetTitle());
    EXPECT_EQ(cloth.GetName(), points.back().GetName());
    EXPECT_EQ(cloth.GetCameraStack(), points.back().GetCameraStack());
    bool found = false;
    for (auto ref : loaded.Tree(one.playerInt))
        if (ref.childId == child->GetNodeId()) {
            found = true;
            EXPECT_EQ(ST_LITERAL("abc"), VaultChronicleNode(loaded.nodes.at(ref.childId)).GetEntryValue());
        }
    EXPECT_TRUE(found);
    for (auto ref : loaded.Tree(two.playerInt))
        EXPECT_NE(ref.childId, child->GetNodeId());
}

TEST(OfflineCallbacks, NestedVaultWait)
{
    int stage = 0;
    plOffline::Post([&] {
        stage = 1;
        plOffline::Post([&] { stage = 2; });
        plOffline::Update();
        EXPECT_EQ(stage, 2);
    });
    EXPECT_EQ(stage, 0);
    plOffline::Update();
    EXPECT_EQ(stage, 2);
}
}
