/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools
Copyright (C) 2011  Cyan Worlds, Inc.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.

Additional permissions under GNU GPL version 3 section 7

If you modify this Program, or any covered work, by linking or
combining it with any of RAD Game Tools Bink SDK, Autodesk 3ds Max SDK,
NVIDIA PhysX SDK, Microsoft DirectX SDK, OpenSSL library, Independent
JPEG Group JPEG library, Microsoft Windows Media SDK, or Apple QuickTime SDK
(or a modified version of those libraries),
containing parts covered by the terms of the Bink SDK EULA, 3ds Max EULA,
PhysX SDK EULA, DirectX SDK EULA, OpenSSL and SSLeay licenses, IJG
JPEG Library README, Windows Media SDK EULA, or QuickTime SDK EULA, the
licensors of this Program grant you additional
permission to convey the resulting work. Corresponding Source for a
non-source form of such a combination shall include the source code for
the parts of OpenSSL and IJG JPEG Library used as well as that of the covered
work.

You can contact Cyan Worlds, Inc. by email legal@cyan.com
 or by snail mail at:
      Cyan Worlds, Inc.
      14617 N Newport Hwy
      Mead, WA   99021

*==LICENSE==*/
#include "plPXPhysicalControllerCore.h"
#include "plKickableLog.h"
#include "plPXConvert.h"
#include "plPhysXAPI.h"
#include "plPXPhysical.h"
#include "plPXSimDefs.h"
#include "plPXSimulation.h"
#include "plPXSubWorld.h"
#include "plSimulationMgr.h"

#include <cmath>
#include <limits>
#include <queue>

#include <extensions/PxShapeExt.h>

#include "hsMath.h"

#include "pnMessage/plSetNetGroupIDMsg.h"
#include "pnSceneObject/plCoordinateInterface.h"
#include "pnSceneObject/plSceneObject.h"
#include "pnSceneObject/plSimulationInterface.h"

#include "plAvatar/plArmatureMod.h"
#include "plAvatar/plAvBrainHuman.h"
#include "plAvatar/plAvLadderModifier.h"
#include "plAvatar/plAvBrainSwim.h"
#include "plAvatar/plSwimRegion.h"
#include "plDrawable/plDrawableGenerator.h"
#include "plMessage/plCollideMsg.h"
#include "plModifier/plDetectorLog.h"
#include "plModifier/plLogicModifier.h"
#include "plModifier/plResponderModifier.h"
#include "pnMessage/plNotifyMsg.h"
#include "plPhysical/plCollisionDetector.h"
#include "plPhysical/plPhysicalProxy.h"
#include "plStatusLog/plStatusLog.h"
#include "plSurface/hsGMaterial.h"      // For our proxy
#include "plSurface/plLayerInterface.h" // For our proxy

// ==========================================================================

static std::vector<plPXPhysicalControllerCore*> gControllers;
static std::set<plKey> gInvalidCacheWorlds;

#ifndef PLASMA_EXTERNAL_RELEASE
bool plPXPhysicalControllerCore::fDebugDisplay = false;
#endif // PLASMA_EXTERNAL_RELEASE

constexpr float kSlopeLimit = 55.f;
constexpr float kContactOffset = 0.1f;
constexpr float kStepOffset = 0.4f;

/**
 * The expected maximum height of a "small" kickable.
 * Small kickables are things like firemarbles, sticks, rocks, and leaves that
 * we could simply run over without kicking. Small kickables use a less accurate
 * but more likely to succeed direction vector to allow them to be kicked.
 * \note The fish baskets in Eder Gira are 2.4ft tall.
 */
constexpr float kSmallKickableThreshold = 1.5f;

// ==========================================================================

class plPXControllerFilterCallback : public physx::PxQueryFilterCallback
{
public:
    physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& filterData,
                                          const physx::PxShape* shape,
                                          const physx::PxRigidActor* actor,
                                          physx::PxHitFlags& queryFlags) override
    {
        auto data = static_cast<plPXActorData*>(actor->userData);
        if (!data || !data->GetPhysical())
            return physx::PxQueryHitType::eNONE;

        // Disabled Physicals are not hit.
        if (data->GetPhysical()->GetProperty(plSimulationInterface::kDisable))
            return physx::PxQueryHitType::eNONE;

        // For now, any hit is a blocking hit. This could be expanded later, if needed.
        return physx::PxQueryHitType::eBLOCK;
    }

    physx::PxQueryHitType::Enum postFilter(const physx::PxFilterData& filterData,
                                           const physx::PxQueryHit& hit) override
    {
        hsAssert(0, "plPXControllerFilterCallback::postFilter() should not be used.");
        return physx::PxQueryHitType::eNONE;
    }
};

// ==========================================================================

class plPXControllerHitReport : public physx::PxUserControllerHitReport
{
protected:
    void IApplyHitForce(physx::PxRigidBody* body, const physx::PxExtendedVec3& worldPos, physx::PxVec3 force) const
    {
        // This is (supposedly) the avatar's mass. I intended for this to be the mass unit
        // for an eIMPULSE force, but the results of that suck. It works great as a scale
        // for eVELOCITY_CHANGE, however.
        force *= 120.f;

        // Nuts, eVELOCITY_CHANGE forces are banned in PxRigidBodyExt::addForceAtPos().
        // So, do it manually here so we can use any mode we want.
        physx::PxTransform globalPose = body->getGlobalPose();
        physx::PxVec3 centerOfMass = globalPose.transform(body->getCMassLocalPose().p);
        physx::PxVec3 torque = (physx::toVec3(worldPos) - centerOfMass).cross(force);
        body->addForce(force, physx::PxForceMode::eVELOCITY_CHANGE);
        body->addTorque(torque, physx::PxForceMode::eVELOCITY_CHANGE);
        plKickableLog_Green(
            "Applying force ({.2f}, {.2f}, {.2f})",
            force.x, force.y, force.z
        );
        plKickableLog_Green(
            "Applying torque ({.2f}, {.2f}, {.2f})",
            torque.x, torque.y, torque.z
        );
    }

public:
    void onShapeHit(const physx::PxControllerShapeHit& hit) override
    {
        plPXActorData* controller = static_cast<plPXActorData*>(hit.controller->getUserData());
        plPXActorData* actor = static_cast<plPXActorData*>(hit.actor->userData);
        if (controller == nullptr || actor == nullptr)
            return;

        controller->GetController()->AddContact(
            actor->GetPhysical(),
            plPXConvert::ExtPoint(hit.worldPos),
            plPXConvert::Vector(hit.worldNormal),
            plPXConvert::Vector(hit.dir),
            hit.length
        );

        // Apply some hit force to kickables - the avatar is not actually a simulated body,
        // so we fake it using some back-of-napkin math here.
        if (actor->GetPhysical()->IsDynamic()) {
            physx::PxRigidDynamic* dynamic = static_cast<physx::PxRigidDynamic*>(hit.actor);
            plKickableLog_White("-----");
            plKickableLog_Yellow(
                "Controller '{}' hit dynamic '{}'\nDirection: ({.2f}, {.2f}, {.2f}), Length: {.2f}",
                controller->str(), actor->str(), hit.dir.x, hit.dir.y, hit.dir.z, hit.length
            );

            // We need to be careful about when we apply vertical force. In the real world, if you stand
            // on the ground, you push down on it, and the ground pushes back up on you. In the simulation,
            // there are no opposite forces, so continued downward force can cause kickables to be killed through
            // the floor. This is bad news for Eder Gira. But, wait! We would prefer to not be able to ride a
            // kickable rocket up into the sky because of a log bouncing off the ground. Further complicating matters,
            // small kickables like said logs will pretty much always be considered hit from above. So that means
            //     - Only apply downward forces if we detect the kickable is not already close to the ground.
            //     - If the kickable is flat-ish, we need a fake force based on the avatar's direction of
            //       travel; otherwise, it's simply stuck underneath us.
            physx::PxVec3 hitDir = hit.dir;

            plPXFilterData filterData;
            filterData.SetGroups((1 << plSimDefs::kGroupStatic) |
                                 (1 << plSimDefs::kGroupDynamicBlocker));
            physx::PxQueryFilterData queryFilter(filterData, physx::PxQueryFlag::eSTATIC |
                                                             physx::PxQueryFlag::eDYNAMIC |
                                                             physx::PxQueryFlag::ePREFILTER);
            physx::PxSceneQueryFlags outputFlags;
            physx::PxSweepHit sweepHit;
            plPXControllerFilterCallback filterCallback;
            bool onGround = physx::PxSceneQueryExt::sweepSingle(
                *(hit.actor->getScene()),
                hit.shape->getGeometry().any(),
                hit.actor->getGlobalPose(),
                hitDir,
                0.1f,
                outputFlags,
                sweepHit,
                queryFilter,
                &filterCallback
            );

            // `hit.length` is is the fraction of the movement delta we were in contact.
            float hitTime = controller->GetController()->fSimLength * hit.length;

            const hsVector3& avLinVel = controller->GetController()->GetLinearVelocity();
            float hitUpComponent = std::fabs(hitDir.dot(hit.controller->getUpDirection()));
            if (onGround && hitUpComponent >= .2f) {
                plKickableLog_Blue(
                    "The kickable is on '{}' and we have a upward magnitude of {.2f}",
                    sweepHit.actor->getName(), hitUpComponent
                );
                physx::PxGeometryHolder geom = hit.shape->getGeometry();
                physx::PxBounds3 bbox = physx::PxGeometryQuery::getWorldBounds(geom.any(), hit.shape->getLocalPose());
                float zext = bbox.getExtents(2);
                // Tiny kickable, so shoot it off into the distance.
                if (zext <= kSmallKickableThreshold) {
                    plKickableLog_Blue("Standing on top of tiny kickable with Z-extent {.2f}", zext);
                    physx::PxVec3 force(avLinVel.fX, avLinVel.fY, 0.f);
                    force.normalize();
                    plKickableLog_Green(
                        "Using renormalized avatar velocity as direction: ({.2f}, {.2f}, {.2f})",
                        force.x, force.y, force.z
                    );
                    // This calculation has been fairly carefully empirically scienced to produce a good
                    // result. We need to give this force a slight boost to ensure that we don't get on
                    // top of some tiny kickable and start blasting off to the moon.
                    force *= std::max(3.f, avLinVel.Magnitude()) * hitTime;
                    IApplyHitForce(dynamic, hit.worldPos, force);
                } else {
                    plKickableLog_Red("Standing on top of tall kickable with Z-extent {.2f} - no force will be applied.", zext);
                }
            } else {
                plKickableLog_Green(
                    "Ground: [{}], using PhysX hit direction: ({.2f}, {.2f}, {.2f})",
                    onGround, hitDir.x, hitDir.y, hitDir.z
                );
                // This calculation has been fairly carefully empirically scienced to produce a good
                // result. The length value here is generally trustworthy, especially when running,
                // but walking into the object can result in tiny lengths that result in poor
                // object displacement, resulting in stuttering movement because the kickable moves
                // slightly, then we move forward the same distance and are blocked, the kickable moves
                // forward, then we move forward the same distance and are blocked... ad nauseum
                physx::PxVec3 force = hitDir * std::max(3.f, avLinVel.Magnitude()) * hitTime;
                IApplyHitForce(dynamic, hit.worldPos, force);
            }
        }
    }

    void onControllerHit(const physx::PxControllersHit& hit) override
    {
        // Right now, these are just avatars and quabs. So, we don't care.
    }

    void onObstacleHit(const physx::PxControllerObstacleHit& hit) override
    {
        // Obstacles are currently unused by Plasma.
        hsAssert(0, "How did we get here?");
    }
} static s_HitReport;

// ==========================================================================

class plPXControllerBehaviorCallback : public physx::PxControllerBehaviorCallback
{
    plPXPhysicalControllerCore* fController;

public:
    plPXControllerBehaviorCallback(plPXPhysicalControllerCore* controller)
        : fController(controller)
    { }

    physx::PxControllerBehaviorFlags getBehaviorFlags(const physx::PxShape& shape, const physx::PxActor& actor) override
    {
        physx::PxControllerBehaviorFlags flags;
        if (fController->fMovementStrategy->IsRiding())
            flags.set(physx::PxControllerBehaviorFlag::eCCT_CAN_RIDE_ON_OBJECT);
        if (fController->fMovementStrategy->AllowSliding())
            flags.set(physx::PxControllerBehaviorFlag::eCCT_SLIDE);

        plPXActorData* data = static_cast<plPXActorData*>(actor.userData);
        if (data == nullptr || data->GetPhysical() == nullptr)
            return flags;

        if (data->GetPhysical()->IsDynamic()) {
            physx::PxGeometryHolder geom = shape.getGeometry();
            physx::PxBounds3 bbox = physx::PxGeometryQuery::getWorldBounds(geom.any(), shape.getLocalPose());
            if (bbox.getExtents(2) < kSmallKickableThreshold) {
                // Slide off of small kickables. Don't ride them.
                flags.clear(physx::PxControllerBehaviorFlag::eCCT_CAN_RIDE_ON_OBJECT);
                flags.set(physx::PxControllerBehaviorFlag::eCCT_SLIDE);
                flags.set(physx::PxControllerBehaviorFlag::eCCT_USER_DEFINED_RIDE);
            } else {
                flags.clear(physx::PxControllerBehaviorFlag::eCCT_SLIDE);
            }
        } else if (data->GetPhysical()->IsInLOSDB(plSimDefs::kLOSDBAvatarWalkable)) {
            // Don't slide down walkable surfaces.
            flags.clear(physx::PxControllerBehaviorFlag::eCCT_SLIDE);
        }

        return flags;
    }

    physx::PxControllerBehaviorFlags getBehaviorFlags(const physx::PxController& controller) override
    {
        return physx::PxControllerBehaviorFlag::eCCT_USER_DEFINED_RIDE;
    }

    physx::PxControllerBehaviorFlags getBehaviorFlags(const physx::PxObstacle& obstacle) override
    {
        return physx::PxControllerBehaviorFlag::eCCT_USER_DEFINED_RIDE;
    }
};

// ==========================================================================

plPhysicalControllerCore* plPhysicalControllerCore::Create(plKey ownerSO, float height, float width)
{
    float radius = width / 2.0f;
    float realHeight = (height - width) + .8f;
    return new plPXPhysicalControllerCore(std::move(ownerSO), realHeight, radius);
}

plPXPhysicalControllerCore::plPXPhysicalControllerCore(plKey ownerSO, float height, float radius)
    : plPhysicalControllerCore(std::move(ownerSO), height, radius),
      fController(),
      fBehaviorCallback(std::make_unique<plPXControllerBehaviorCallback>(this)),
      fProxyGen()
{
    ICreateController(fLocalPosition);
    gControllers.push_back(this);
}

plPXPhysicalControllerCore::~plPXPhysicalControllerCore()
{
    gControllers.erase(std::find(gControllers.begin(), gControllers.end(), this));
    IDeleteController();
}

void plPXPhysicalControllerCore::Enable(bool enable)
{
    if (IsEnabled() != enable) {
        hsChangeBits(fFlags, kDisableCollision, !enable);
        plPXFilterData::SetActorFlags(fController->getActor(), fFlags);
    }
}

void plPXPhysicalControllerCore::SetSubworld(const plKey& world)
{
    if (fWorldKey != world) {
        // We need our real global location here, not the interpolated location
        fLocalRotation.MakeMatrix(&fLastGlobalLoc);
        fLastGlobalLoc.SetTranslate(&fLocalPosition);
        if (fWorldKey)
        {
            hsMatrix44 prevSubL2W;
            fPrevSubworldW2L.GetInverse(&prevSubL2W);
            fLastGlobalLoc = prevSubL2W * fLastGlobalLoc;
        }
        // Update our scene object so the change isn't wiped out
        plSceneObject* so = plSceneObject::ConvertNoRef(fOwner->ObjectIsLoaded());
        if (so)
        {
            hsMatrix44 globalLocInv;
            fLastGlobalLoc.GetInverse(&globalLocInv);
            so->SetTransform(fLastGlobalLoc, globalLocInv);
            so->FlushTransform();
        }

        // Update Local Position and rotation
        fWorldKey = world;
        const plCoordinateInterface* subworldCI = GetSubworldCI();
        if (subworldCI)
        {
            fPrevSubworldW2L = subworldCI->GetWorldToLocal();
            hsMatrix44 l2s = fPrevSubworldW2L * fLastGlobalLoc;
            l2s.GetTranslate(&fLocalPosition);
            fLocalRotation.SetFromMatrix44(l2s);
        }
        else
        {
            fPrevSubworldW2L.Reset();
            fLastGlobalLoc.GetTranslate(&fLocalPosition);
            fLocalRotation.SetFromMatrix44(fLastGlobalLoc);
        }

        fLastLocalPosition = fLocalPosition;

        // Move into the doggone new world.
        ICreateController(fLocalPosition);
    }
}

void plPXPhysicalControllerCore::GetState(hsPoint3& pos, float& zRot)
{
    // Temporarily use the position point while we get the z rotation
    fLocalRotation.NormalizeIfNeeded();
    fLocalRotation.GetAngleAxis(&zRot, (hsVector3*)&pos);

    if (pos.fZ < 0)
        zRot = hsConstants::two_pi<float> - zRot; // axis is backwards, so reverse the angle too

    pos = fLocalPosition;
}
void plPXPhysicalControllerCore::SetState(const hsPoint3& pos, float zRot)
{
    plSceneObject* so = plSceneObject::ConvertNoRef(fOwner->ObjectIsLoaded());
    if (so)
    {
        hsQuat worldRot;
        hsVector3 zAxis(0.f, 0.f, 1.f);
        worldRot.SetAngleAxis(zRot, zAxis);

        hsMatrix44 l2w, w2l;
        worldRot.MakeMatrix(&l2w);
        l2w.SetTranslate(&pos);

        // Localize new position and rotation to global coords if we're in a subworld
        const plCoordinateInterface* ci = GetSubworldCI();
        if (ci)
        {
            const hsMatrix44& subworldL2W = ci->GetLocalToWorld();
            l2w = subworldL2W * l2w;
        }
        l2w.GetInverse(&w2l);
        so->SetTransform(l2w, w2l);
        so->FlushTransform();
    }
}

void plPXPhysicalControllerCore::SetLOSDB(plSimDefs::plLOSDB losDB)
{
    plPhysicalControllerCore::SetLOSDB(losDB);
    if (fController)
        plPXFilterData::Initialize(fController->getActor(), plSimDefs::kGroupAvatar, 0, losDB);
}

void plPXPhysicalControllerCore::SetMovementStrategy(plMovementStrategy* strategy)
{
    fMovementStrategy = strategy;
}

void plPXPhysicalControllerCore::SetGlobalLoc(const hsMatrix44& l2w, bool kinematic)
{
    fLastGlobalLoc = l2w;

    // Update our local position and rotation
    const plCoordinateInterface* subworldCI = GetSubworldCI();
    if (subworldCI) {
        hsMatrix44 l2s = fPrevSubworldW2L * l2w;

        l2s.GetTranslate(&fLocalPosition);
        fLocalRotation.SetFromMatrix44(l2s);
    } else {
        l2w.GetTranslate(&fLocalPosition);
        fLocalRotation.SetFromMatrix44(l2w);
    }
    fLastLocalPosition = fLocalPosition;

    fController->setFootPosition(plPXConvert::ExtPoint(fLocalPosition));

    // Normally, setting the foot position updates the underlying actor's kinematic target.
    // On the next simulation step, this will cause the actor to move from the previous
    // transform to the target, hitting and triggering anything along that path. That's generally
    // what we want to do... except for in the case of things like changing Ages. So, in that
    // case, we can forcibly set the current transform to the target to avoid that chaos.
    if (!kinematic) {
        physx::PxTransform kineTarget;
        fController->getActor()->getKinematicTarget(kineTarget);
        fController->getActor()->setGlobalPose(kineTarget);
    }
}

void plPXPhysicalControllerCore::GetPositionSim(hsPoint3& pos)
{
    pos = plPXConvert::ExtPoint(fController->getFootPosition());
}

void plPXPhysicalControllerCore::SetPositionSim(const hsPoint3& pos)
{
    fController->setFootPosition(plPXConvert::ExtPoint(pos));
}

static physx::PxQueryFilterData WalkingQueryFilter(uint32_t groups = plPhysicalControllerCore::kWalkCollisionGroups)
{
    plPXFilterData data;
    data.SetGroups(groups);
    return physx::PxQueryFilterData(data, physx::PxQueryFlag::eSTATIC |
        physx::PxQueryFlag::eDYNAMIC | physx::PxQueryFlag::ePREFILTER);
}

struct plPXTeleportLadderEntry
{
    const plSceneObject* fObject;
    const plAvLadderMod* fNative;
    const plLogicModifier* fScripted;
};

static std::optional<plPXTeleportLadderEntry> GetLadderEntry(const physx::PxRigidActor& actor)
{
    const auto* actorData = static_cast<const plPXActorData*>(actor.userData);
    const auto* physical = actorData ? actorData->GetPhysical() : nullptr;
    const auto key = physical ? physical->GetObjectKey() : plKey{};
    const auto* object = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
    if (!object)
        return std::nullopt;
    if (const auto* ladder = plAvLadderMod::ConvertNoRef(object->GetModifierByType(plAvLadderMod::Index()))) {
        if (ladder->IsEnabled())
            return plPXTeleportLadderEntry{ object, ladder, nullptr };
        return std::nullopt;
    }
    for (size_t i = 0; i < object->GetNumModifiers(); ++i) {
        const auto* logic = plLogicModifier::ConvertNoRef(object->GetModifier(i));
        if (logic && !logic->Disabled() && logic->GetVRTeleportLadderPartner())
            return plPXTeleportLadderEntry{ object, nullptr, logic };
    }
    return std::nullopt;
}

class plPXTeleportPathFilter : public plPXControllerFilterCallback
{
public:
    explicit plPXTeleportPathFilter(bool allowPanicLink = true) : fAllowPanicLink(allowPanicLink) { }

    physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& data,
                                          const physx::PxShape* shape,
                                          const physx::PxRigidActor* actor,
                                          physx::PxHitFlags& flags) override
    {
        const auto result = plPXControllerFilterCallback::preFilter(data, shape, actor, flags);
        if (result == physx::PxQueryHitType::eNONE)
            return result;

        const auto* physical = static_cast<plPXActorData*>(actor->userData)->GetPhysical();
        // A released exclusion region is a detector. PhysX cannot switch a
        // triangle mesh to a trigger shape, so its shape flags can stay solid.
        if (physical->GetGroup() != plSimDefs::kGroupDetector)
            return result;
        const auto key = physical->GetObjectKey();
        const auto* region = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
        if (!region)
            return physx::PxQueryHitType::eNONE;
        if (fAllowPanicLink && region->GetModifierByType(plPanicLinkRegion::Index()))
            return physx::PxQueryHitType::eBLOCK;
        for (size_t i = 0; i < region->GetNumModifiers(); ++i) {
            const auto* logic = plLogicModifier::ConvertNoRef(region->GetModifier(i));
            if (logic && logic->IsVRTeleportLinkRegion() && !logic->Disabled())
                return physx::PxQueryHitType::eBLOCK;
        }
        return physx::PxQueryHitType::eNONE;
    }

private:
    bool fAllowPanicLink;
};

static std::optional<plControllerHitRecord> TraceTeleportSegmentInScene(const physx::PxScene& scene,
                                                                        const hsPoint3& start, const hsPoint3& end,
                                                                        const std::vector<plKey>* guards = nullptr)
{
    const hsVector3 displacement(&end, &start);
    const float length = displacement.Magnitude();
    if (length < .001f)
        return std::nullopt;
    physx::PxRaycastBuffer result;
    class RayFilter : public plPXControllerFilterCallback
    {
    public:
        explicit RayFilter(const std::vector<plKey>* guards) : fGuards(guards) { }

        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& data, const physx::PxShape* shape,
                                              const physx::PxRigidActor* actor, physx::PxHitFlags& flags) override
        {
            const auto result = plPXControllerFilterCallback::preFilter(data, shape, actor, flags);
            if (result == physx::PxQueryHitType::eNONE || !fGuards || fGuards->empty())
                return result;
            const auto* physical = static_cast<const plPXActorData*>(actor->userData)->GetPhysical();
            const auto key = physical->GetObjectKey();
            return std::find(fGuards->begin(), fGuards->end(), key) != fGuards->end() ? physx::PxQueryHitType::eNONE : result;
        }

    private:
        const std::vector<plKey>* fGuards;
    } filter(guards);
    if (!scene.raycast(plPXConvert::Point(start), plPXConvert::Vector(displacement / length),
                                         length, result, physx::PxHitFlag::eDEFAULT, WalkingQueryFilter(), &filter) ||
        !result.hasBlock)
        return std::nullopt;
    const auto& hit = result.block;
    auto* actor = static_cast<plPXActorData*>(hit.actor->userData);
    return plControllerHitRecord(actor->GetPhysical()->GetKey(), plPXConvert::Point(hit.position),
                                 plPXConvert::Vector(hit.normal), {}, hit.distance);
}

std::optional<plControllerHitRecord> plPXPhysicalControllerCore::TraceTeleportSegment(const hsPoint3& start,
                                                                                      const hsPoint3& end) const
{
    return TraceTeleportSegmentInScene(*fController->getScene(), start, end);
}

struct plPXPhysicalControllerCore::SubworldRoute
{
    physx::PxScene* fDestinationScene;
    hsMatrix44 fToDestination;
    hsMatrix44 fToSource;
    hsPoint3 fBoundary;
    hsVector3 fDirection;

    float DistanceFromBoundary(const hsPoint3& point) const
    {
        return hsVector3(&point, &fBoundary) * fDirection;
    }

    std::optional<plControllerHitRecord> TraceDestination(const hsPoint3& from, const hsPoint3& to) const
    {
        auto hit = TraceTeleportSegmentInScene(*fDestinationScene, fToDestination * from, fToDestination * to);
        if (hit) {
            hit->Point = fToSource * hit->Point;
            hit->Normal = fToSource * hit->Normal;
        }
        return hit;
    }
};

std::optional<plPhysicalControllerCore::SubworldTeleport> plPXPhysicalControllerCore::TraceTeleportSubworld(
    std::vector<hsPoint3>& arc, bool canPanicLink, bool logFailure) const
{
    struct Region
    {
        plKey fKey;
        plKey fWorld;
        bool fOnExit;
        const plPhysical* fGuard;
    };
    const auto getRegion = [](const physx::PxRigidActor& actor) -> std::optional<Region> {
        const auto* data = static_cast<const plPXActorData*>(actor.userData);
        const auto* physical = data ? data->GetPhysical() : nullptr;
        if (!physical || physical->GetProperty(plSimulationInterface::kDisable))
            return std::nullopt;
        const auto key = physical->GetObjectKey();
        const auto* object = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
        if (!object)
            return std::nullopt;
        if (const auto* native = plSubworldRegionDetector::ConvertNoRef(object->GetModifierByType(plSubworldRegionDetector::Index())))
            return Region{ native->GetKey(), native->GetSubworldKey(), native->TriggersOnExit(), nullptr };
        for (size_t i = 0; i < object->GetNumModifiers(); ++i) {
            const auto* logic = plLogicModifier::ConvertNoRef(object->GetModifier(i));
            if (!logic || !logic->IsVRTeleportSubworldExit() || logic->Disabled())
                continue;
            const auto& guardKey = logic->GetVRTeleportSubworldExitGuard();
            const auto* guard = guardKey ? plSceneObject::ConvertNoRef(guardKey->ObjectIsLoaded()) : nullptr;
            const auto* sim = guard ? guard->GetSimulationInterface() : nullptr;
            const auto* guardPhysical = sim ? sim->GetPhysical() : nullptr;
            if (guardKey && (!guardPhysical || guardPhysical->GetWorldKey() != physical->GetWorldKey()))
                continue;
            return Region{ key, {}, true, guardPhysical };
        }
        return std::nullopt;
    };
    class RegionFilter : public plPXControllerFilterCallback
    {
    public:
        explicit RegionFilter(const decltype(getRegion)& getRegion) : fGetRegion(getRegion) { }

        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData&, const physx::PxShape*,
                                              const physx::PxRigidActor* actor, physx::PxHitFlags&) override
        {
            return fGetRegion(*actor) ? physx::PxQueryHitType::eTOUCH : physx::PxQueryHitType::eNONE;
        }

    private:
        const decltype(getRegion)& fGetRegion;
    } filter(getRegion);

    const auto feet = plPXConvert::ExtPoint(fController->getFootPosition());
    const hsVector3 horizontal(arc.back().fX - feet.fX, arc.back().fY - feet.fY, 0.f);
    const float length = horizontal.Magnitude();
    if (length < .45f)
        return std::nullopt;
    const auto direction = horizontal / length;
    const auto axis = plPXConvert::Vector(direction);
    auto* scene = fController->getScene();
    const auto detectorQuery = WalkingQueryFilter(1 << plSimDefs::kGroupDetector);
    const auto chest = plPXConvert::Point(feet + hsVector3(0.f, 0.f, 2.f));
    const auto end = chest + plPXConvert::Vector(horizontal);
    const physx::PxVec3 downToFeet(0.f, 0.f, -1.7f);
    physx::PxOverlapBufferN<32> hits;
    const physx::PxBoxGeometry bounds(std::abs(horizontal.fX) * .5f + .1f,
                                      std::abs(horizontal.fY) * .5f + .1f, .95f);
    scene->overlap(bounds, physx::PxTransform((chest + end + downToFeet) * .5f), hits,
                   detectorQuery, &filter);

    std::optional<Region> selected;
    float nearest = length;
    hsPoint3 boundary;
    hsVector3 boundaryNormal;
    const physx::PxSphereGeometry point(.01f);
    for (physx::PxU32 i = 0; i < hits.getNbTouches(); ++i) {
        const auto& hit = hits.getTouch(i);
        auto region = getRegion(*hit.actor);
        if (!region || region->fWorld == fWorldKey)
            continue;
        const auto geometry = hit.shape->getGeometry();
        const auto pose = physx::PxShapeExt::getGlobalPose(*hit.shape, *hit.actor);
        if (region->fGuard) {
            hsPoint3 guardCenter;
            region->fGuard->GetPositionSim(guardCenter);
            const auto center = plPXConvert::Point(physx::PxGeometryQuery::getWorldBounds(geometry.any(), pose).getCenter());
            if (hsVector3(&center, &guardCenter) * direction <= 0.f)
                continue;
        }
        const auto traceRegion = [&](const physx::PxVec3& from, const physx::PxVec3& to,
                                     physx::PxRaycastHit& crossing) {
            if (region->fOnExit &&
                ((!region->fGuard && !physx::PxGeometryQuery::overlap(point, physx::PxTransform(from), geometry.any(), pose)) ||
                 physx::PxGeometryQuery::overlap(point, physx::PxTransform(to), geometry.any(), pose)))
                return false;
            return physx::PxGeometryQuery::raycast(region->fOnExit ? to : from, region->fOnExit ? -axis : axis,
                                                   geometry.any(), pose, length, physx::PxHitFlag::eDEFAULT, 1, &crossing) != 0;
        };
        physx::PxRaycastHit crossing;
        // A low deck trigger can catch the legs while the chest clears it.
        if (!traceRegion(chest, end, crossing) &&
            (region->fOnExit || !traceRegion(chest + downToFeet, end + downToFeet, crossing)))
            continue;
        const float distance = region->fOnExit ? length - crossing.distance : crossing.distance;
        if (distance >= nearest)
            continue;
        auto normal = plPXConvert::Vector(region->fOnExit ? crossing.normal : -crossing.normal);
        normal.fZ = 0.f;
        boundaryNormal = normal.MagnitudeSquared() > .01f ? normal / normal.Magnitude() : direction;
        nearest = distance;
        boundary = feet + direction * distance;
        selected = std::move(region);
    }
    if (!selected && fWorldKey) {
        // Some moving platforms return falling avatars to the main world
        // through a detector below the deck, underneath the walking probes.
        physx::PxBounds3 trajectory = physx::PxBounds3::empty();
        for (const auto& sample : arc)
            trajectory.include(plPXConvert::Point(sample));
        trajectory.fattenFast(.1f);
        physx::PxOverlapBufferN<32> dropRegions;
        scene->overlap(physx::PxBoxGeometry(trajectory.getExtents()), physx::PxTransform(trajectory.getCenter()),
                       dropRegions, detectorQuery, &filter);
        for (size_t i = 1; i < arc.size() && !selected; ++i) {
            const auto from = plPXConvert::Point(arc[i - 1]);
            const auto delta = plPXConvert::Point(arc[i]) - from;
            const float span = delta.magnitude();
            if (delta.z >= 0.f || span < .001f)
                continue;
            float closest = span;
            for (physx::PxU32 j = 0; j < dropRegions.getNbTouches(); ++j) {
                const auto& hit = dropRegions.getTouch(j);
                auto region = getRegion(*hit.actor);
                if (!region || region->fOnExit || region->fWorld)
                    continue;
                const auto geometry = hit.shape->getGeometry();
                const auto pose = physx::PxShapeExt::getGlobalPose(*hit.shape, *hit.actor);
                physx::PxRaycastHit crossing;
                if (!physx::PxGeometryQuery::raycast(from, delta / span, geometry.any(), pose, closest,
                                                    physx::PxHitFlag::eDEFAULT, 1, &crossing) ||
                    crossing.distance <= 0.f || crossing.normal.z < .7f)
                    continue;
                closest = crossing.distance;
                boundary = plPXConvert::Point(crossing.position);
                boundaryNormal.Set(0.f, 0.f, -1.f);
                selected = std::move(region);
            }
        }
    }
    if (!selected)
        return std::nullopt;

    const auto* source = GetSubworldCI();
    const auto* destination = selected->fWorld ? plSceneObject::ConvertNoRef(selected->fWorld->ObjectIsLoaded()) : nullptr;
    const auto* coords = destination ? destination->GetCoordinateInterface() : nullptr;
    auto* destinationScene = plSimulationMgr::GetInstance()->GetPhysX()->FindScene(selected->fWorld);
    const auto& identity = hsMatrix44::IdentityMatrix();
    const SubworldRoute route{
        destinationScene, (coords ? coords->GetWorldToLocal() : identity) * (source ? source->GetLocalToWorld() : identity),
        (source ? source->GetWorldToLocal() : identity) * (coords ? coords->GetLocalToWorld() : identity),
        boundary, boundaryNormal,
    };
    SubworldTeleport result{ selected->fKey, selected->fWorld, {}, {}, {} };
    const float panicDepth = kGravityMagnitude * (plAvBrainHuman::kAirTimePanicThreshold - .5f);
    const auto findDrop = [&](const hsPoint3& aim) {
        if (const auto drop = IFindTeleportDrop(aim, panicDepth,
                                                canPanicLink, !canPanicLink || selected->fWorld, &route)) {
            result.fFallStart = *drop;
            result.fFallStartsInDestination = route.DistanceFromBoundary(*drop) >= 0.f;
            if (result.fFallStartsInDestination)
                result.fDestination = route.fToDestination * *drop;
        }
    };
    bool crossed = false;
    for (size_t i = 1; i < arc.size(); ++i) {
        auto from = arc[i - 1];
        const auto& to = arc[i];
        if (!crossed) {
            const float before = route.DistanceFromBoundary(from);
            const float after = route.DistanceFromBoundary(to);
            if (after < 0.f) {
                if (TraceTeleportSegment(from, to))
                    return std::nullopt;
                continue;
            }
            if (before < 0.f) {
                const auto boundary = from + (to - from) * (-before / (after - before));
                if (TraceTeleportSegment(from, boundary))
                    return std::nullopt;
                from = boundary;
            }
            crossed = true;
        }
        if (!destinationScene || (selected->fWorld && !coords)) {
            arc.resize(i + 1);
            arc.back() = from;
            return result;
        }
        if (auto hit = route.TraceDestination(from, to)) {
            if (logFailure)
                hsStatusMessageF("OpenXR movement: tracing {} to {} through {}.",
                                 fWorldKey ? fWorldKey->GetName() : ST::string("main world"),
                                 selected->fWorld ? selected->fWorld->GetName() : ST::string("main world"),
                                 selected->fKey->GetName());
            if (auto landing = IFindTeleportDestination(*hit, arc.front(), logFailure, &route))
                result.fDestination = route.fToDestination * *landing;
            else if (!IsTeleportSurfaceWalkable(*hit) || hit->Point.fZ < feet.fZ - panicDepth)
                findDrop(hit->Point);
            arc.resize(i + 1);
            arc.back() = hit->Point;
            result.fSurface = std::move(hit);
            return result;
        }
    }
    if (!crossed)
        return std::nullopt;
    // The long vertical fallback is a floor probe, not part of the visible arc.
    findDrop(arc.back());
    arc.pop_back();
    return result;
}

bool plPXPhysicalControllerCore::IsTeleportSurfaceWalkable(const plControllerHitRecord& surface) const
{
    return surface.Normal.fZ >= fController->getSlopeLimit();
}

std::optional<plControllerHitRecord> plPXPhysicalControllerCore::TraceTeleportWater(const hsPoint3& from,
                                                                                    const hsPoint3& to) const
{
    const hsVector3 delta(&to, &from);
    const float length = delta.Magnitude();
    if (length < .001f || delta.fZ >= 0.f)
        return std::nullopt;
    class WaterFilter : public plPXControllerFilterCallback
    {
        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& data, const physx::PxShape* shape,
                                              const physx::PxRigidActor* actor, physx::PxHitFlags& flags) override
        {
            if (plPXControllerFilterCallback::preFilter(data, shape, actor, flags) == physx::PxQueryHitType::eNONE)
                return physx::PxQueryHitType::eNONE;
            const auto* physical = static_cast<const plPXActorData*>(actor->userData)->GetPhysical();
            const auto key = physical->GetObjectKey();
            const auto* object = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
            const auto* water = object ? plSwimRegionInterface::ConvertNoRef(
                object->GetGenericInterface(plSwimRegionInterface::Index())) : nullptr;
            return water ? physx::PxQueryHitType::eBLOCK : physx::PxQueryHitType::eNONE;
        }
    } filter;
    plPXFilterData data;
    data.SetLOSDBs(plSimDefs::kLOSDBSwimRegion);
    const physx::PxQueryFilterData query(data, physx::PxQueryFlag::eSTATIC |
        physx::PxQueryFlag::eDYNAMIC | physx::PxQueryFlag::ePREFILTER);
    physx::PxRaycastBuffer hit;
    if (!fController->getScene()->raycast(plPXConvert::Point(from), plPXConvert::Vector(delta / length),
                                         length, hit, physx::PxHitFlag::eDEFAULT, query, &filter) || !hit.hasBlock)
        return std::nullopt;
    const auto* physical = static_cast<const plPXActorData*>(hit.block.actor->userData)->GetPhysical();
    return plControllerHitRecord(physical->GetObjectKey(), plPXConvert::Point(hit.block.position),
                                 plPXConvert::Vector(hit.block.normal), {}, hit.block.distance);
}

std::optional<plPhysicalControllerCore::SwimTeleport> plPXPhysicalControllerCore::FindSwimTeleport(
    const plControllerHitRecord& hit, bool water, bool swimming) const
{
    const hsVector3 up(0.f, 0.f, 1.f);
    const auto start = plPXConvert::ExtPoint(fController->getFootPosition());
    const float depth = plAvBrainSwim::kMinSwimDepth + .15f;
    auto* scene = fController->getScene();
    plPXTeleportPathFilter filter;
    const auto query = WalkingQueryFilter(kWalkCollisionGroups | (1 << plSimDefs::kGroupDetector));

    const auto isClear = [&](const hsPoint3& foot) {
        const auto [capsule, pose] = IGetCapsule(foot);
        auto overlapQuery = query;
        overlapQuery.flags |= physx::PxQueryFlag::eNO_BLOCK;
        physx::PxOverlapBufferN<1> overlap;
        return !scene->overlap(capsule, pose, overlap, overlapQuery, &filter);
    };
    const auto sweepClear = [&](const hsPoint3& from, const hsPoint3& to) {
        const hsVector3 delta(&to, &from);
        const float length = delta.Magnitude();
        if (length < .001f)
            return true;
        auto [capsule, pose] = IGetCapsule(from);
        // Match the walking step allowance at the bottom of the route.
        capsule.halfHeight -= .15f;
        pose.p.z += .15f;
        physx::PxSweepBuffer obstruction;
        return !scene->sweep(capsule, pose, plPXConvert::Vector(delta / length), length,
                             obstruction, physx::PxHitFlag::eDEFAULT, query, &filter);
    };
    const auto canReach = [&](const hsPoint3& foot, bool deck) {
        if (!isClear(foot))
            return false;
        if (sweepClear(start, foot))
            return true;
        const float height = std::max(start.fZ, foot.fZ) + (deck ? .65f : .4f);
        auto aboveStart = start;
        auto aboveEnd = foot;
        aboveStart.fZ = aboveEnd.fZ = height;
        return sweepClear(start, aboveStart) && sweepClear(aboveStart, aboveEnd) && sweepClear(aboveEnd, foot);
    };

    if (water) {
        const auto foot = hit.Point - up * depth;
        if (!TraceTeleportSegment(hit.Point, foot) && canReach(foot, false))
            return SwimTeleport{ foot, hit.Point, hit.PhysHit, hit.Point.fZ };
        return std::nullopt;
    }
    if (!swimming)
        return std::nullopt;

    const auto tryShore = [&](const plControllerHitRecord& ground, bool ledge) -> std::optional<SwimTeleport> {
        if (!IsTeleportSurfaceWalkable(ground))
            return std::nullopt;
        auto foot = ground.Point;
        foot.fZ += .08f + (fRadius + kContactOffset) * (1.f / ground.Normal.fZ - 1.f);
        if (foot.fZ > start.fZ + depth + (ledge ? 5.f : 1.f) ||
            TraceTeleportWater(foot + up * 10.f, foot + up * (depth - .25f)) ||
            !canReach(foot, true))
            return std::nullopt;
        return SwimTeleport{ foot, ground.Point, {}, 0.f };
    };
    if (auto shore = tryShore(hit, false))
        return shore;

    class SwimExitFilter : public plPXControllerFilterCallback
    {
        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& data, const physx::PxShape* shape,
                                              const physx::PxRigidActor* actor, physx::PxHitFlags& flags) override
        {
            if (plPXControllerFilterCallback::preFilter(data, shape, actor, flags) == physx::PxQueryHitType::eNONE)
                return physx::PxQueryHitType::eNONE;
            const auto* physical = static_cast<const plPXActorData*>(actor->userData)->GetPhysical();
            const auto key = physical->GetObjectKey();
            const auto* object = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
            if (object) {
                for (size_t i = 0; i < object->GetNumModifiers(); ++i) {
                    const auto* logic = plLogicModifier::ConvertNoRef(object->GetModifier(i));
                    const auto* notify = logic && !logic->Disabled() ? logic->GetNotify() : nullptr;
                    for (size_t j = 0; notify && j < notify->GetNumReceivers(); ++j) {
                        const auto& receiver = notify->GetReceiver(j);
                        const auto* responder = receiver ? plResponderModifier::ConvertNoRef(receiver->ObjectIsLoaded()) : nullptr;
                        if (responder && responder->HasOneShotAnimation("SwimDockExit"))
                            return physx::PxQueryHitType::eBLOCK;
                    }
                }
            }
            return physx::PxQueryHitType::eNONE;
        }
    } exitFilter;
    const hsVector3 horizontal(hit.Point.fX - start.fX, hit.Point.fY - start.fY, 0.f);
    const float span = horizontal.Magnitude();
    if (span < .45f)
        return std::nullopt;
    const auto direction = horizontal / span;
    const auto detectorQuery = WalkingQueryFilter(1 << plSimDefs::kGroupDetector);
    bool hasExit = false;
    for (const float height : { 2.f, depth, depth + 1.f }) {
        physx::PxRaycastBuffer region;
        if (scene->raycast(plPXConvert::Point(start + up * height), plPXConvert::Vector(direction),
                           span + 2.f, region, physx::PxHitFlag::eDEFAULT, detectorQuery, &exitFilter) &&
            region.hasBlock && region.block.distance + 5.f >= span) {
            hasExit = true;
            break;
        }
    }
    if (!hasExit)
        return std::nullopt;
    if (auto shore = tryShore(hit, true))
        return shore;
    // Follow a dock-exit detector to a standable spot past the lip.
    for (float offset = fRadius; offset <= 4.f; offset += .5f) {
        auto above = hit.Point + direction * offset;
        above.fZ = start.fZ + depth + 5.f;
        auto below = above;
        below.fZ = start.fZ + depth - 1.f;
        if (const auto floor = TraceTeleportSegment(above, below)) {
            if (auto shore = tryShore(*floor, true))
                return shore;
        }
    }
    return std::nullopt;
}

std::optional<hsPoint3> plPXPhysicalControllerCore::FindTeleportDestination(const plControllerHitRecord& surface,
                                                                            const hsPoint3& aimOrigin,
                                                                            bool logFailure) const
{
    return IFindTeleportDestination(surface, aimOrigin, logFailure, nullptr);
}

std::optional<hsPoint3> plPXPhysicalControllerCore::IFindTeleportDestination(const plControllerHitRecord& surface,
                                                                             const hsPoint3& aimOrigin,
                                                                             bool logFailure,
                                                                             const SubworldRoute* route) const
{
    const hsPoint3 start = plPXConvert::ExtPoint(fController->getFootPosition());
    const hsVector3 horizontal(surface.Point.fX - start.fX, surface.Point.fY - start.fY, 0.f);
    const float distance = horizontal.Magnitude();
    plKey routeBlocker;
    const auto reject = [&](const char* reason, const plKey& blocker = {}) -> std::optional<hsPoint3> {
        if (logFailure)
            hsStatusMessageF("OpenXR movement: teleport blocked by {} (target {}, obstacle {}, range {.1f} ft, "
                             "rise {.1f} ft, normal z {.2f}).", reason,
                             surface.PhysHit ? surface.PhysHit->GetName() : ST::string{},
                             blocker ? blocker->GetName() : ST::string{},
                             distance, surface.Point.fZ - start.fZ, surface.Normal.fZ);
        return std::nullopt;
    };
    const float minUp = fController->getSlopeLimit();
    if (!IsTeleportSurfaceWalkable(surface))
        return reject("the landing slope");

    constexpr float kGroundSampleSpacing = .45f;
    constexpr float kFloorClearance = .08f;
    constexpr float kJumpRise = 4.f;
    constexpr float kShallowJumpDrop = 16.f;
    constexpr float kJumpReach = 24.f;
    constexpr float kJumpReachPerFootDown = .5f;
    constexpr float kMaxJumpReach = 56.f;
    const float step = fController->getStepOffset();
    const float maxRise = step + .16f;
    const float maxDrop = step + kGroundSampleSpacing * std::sqrt(1.f - minUp * minUp) / minUp;
    // Account for the rough triangles the walking capsule normally rides over.
    const float minRouteUp = std::min(minUp, .5f);
    const auto footHeight = [this, kFloorClearance](const plControllerHitRecord& ground) {
        return ground.Point.fZ + (fRadius + kContactOffset) * (1.f / ground.Normal.fZ - 1.f) + kFloorClearance;
    };
    if (distance < kGroundSampleSpacing)
        return std::nullopt;
    const hsVector3 direction = horizontal / distance;
    auto* scene = fController->getScene();
    plPXTeleportPathFilter filter;
    const auto query = WalkingQueryFilter(kWalkCollisionGroups | (1 << plSimDefs::kGroupDetector));
    const float seamWidth = fRadius + kContactOffset + step;
    const auto sweepHits = [&](const physx::PxCapsuleGeometry& capsule, const physx::PxTransform& pose,
                               const physx::PxVec3& axis, float distance) {
        if (distance <= .001f)
            return false;
        const auto sweep = [&](const physx::PxScene& sweepScene, const physx::PxTransform& sweepPose,
                               const physx::PxVec3& direction) {
            physx::PxSweepBuffer hit;
            const bool blocked = sweepScene.sweep(capsule, sweepPose, direction, distance, hit,
                                                  physx::PxHitFlag::eDEFAULT, query, &filter);
            if (logFailure && blocked && hit.hasBlock)
                routeBlocker = static_cast<const plPXActorData*>(hit.block.actor->userData)->GetPhysical()->GetKey();
            return blocked;
        };
        if (!route)
            return sweep(*scene, pose, axis);

        const float from = route->DistanceFromBoundary(plPXConvert::Point(pose.p));
        const float to = route->DistanceFromBoundary(plPXConvert::Point(pose.p + axis * distance));
        if (std::min(from, to) <= seamWidth && sweep(*scene, pose, axis))
            return true;
        if (std::max(from, to) < -seamWidth)
            return false;
        // Physics subworlds use the same vertical axis. Transform the capsule
        // center and sweep direction into the destination simulation.
        auto localPose = pose;
        localPose.p = plPXConvert::Point(route->fToDestination * plPXConvert::Point(pose.p));
        return sweep(*route->fDestinationScene, localPose,
                     plPXConvert::Vector(route->fToDestination * plPXConvert::Vector(axis)));
    };
    struct RoutePoint
    {
        hsPoint3 fFeet;
        float fGroundHeight;
    };
    const auto routeCapsule = [&](const hsPoint3& foot) {
        auto [capsule, pose] = IGetCapsule(foot);
        const float soleLift = std::min(step, capsule.halfHeight);
        capsule.halfHeight -= soleLift * .5f;
        pose.p.z += soleLift * .5f;
        return std::make_tuple(capsule, pose);
    };
    const auto traceClearance = [&](const hsPoint3& from, const hsPoint3& to, const hsVector3& heading,
                                    float span) -> const char* {
        auto [capsule, pose] = routeCapsule(from);
        // Sweep up, across and down, including the full headroom check for a
        // jump. A diagonal sweep downhill can graze otherwise walkable ground.
        const physx::PxVec3 up(0.f, 0.f, 1.f);
        const float clearance = std::max(from.fZ, to.fZ);
        const float rise = clearance - from.fZ;
        const float fall = clearance - to.fZ;
        if (sweepHits(capsule, pose, up, rise))
            return "overhead clearance along the route";
        pose.p.z += rise;
        const auto horizontalStep = plPXConvert::Vector(heading);
        if (sweepHits(capsule, pose, horizontalStep, span))
            return "avatar clearance along the route";
        pose.p += horizontalStep * span;
        if (sweepHits(capsule, pose, -up, fall))
            return "avatar clearance at a step down";
        return nullptr;
    };
    const auto traceStep = [&](RoutePoint& previous, hsPoint3 above, const hsVector3& heading,
                               float stride, bool exactLanding) -> const char* {
        // A dock can sit a step above or below the moving floor. Keep the
        // extra vertical search local to the authored boundary.
        const float stepTolerance = route && std::abs(route->DistanceFromBoundary(above)) <= seamWidth ? step : 0.f;
        above.fZ = previous.fGroundHeight + maxRise + stepTolerance;
        const hsVector3 down(0.f, 0.f, maxRise + maxDrop + 2.f * stepTolerance);
        const auto probe = [&](const hsPoint3& point) {
            if (!route)
                return TraceTeleportSegment(point, point - down);
            const float offset = route->DistanceFromBoundary(point);
            const bool arrived = offset >= 0.f || exactLanding;
            auto ground = arrived ? route->TraceDestination(point, point - down)
                                  : TraceTeleportSegment(point, point - down);
            if (!exactLanding && std::abs(offset) <= seamWidth && (!ground || ground->Normal.fZ < minRouteUp))
                ground = arrived ? TraceTeleportSegment(point, point - down)
                                 : route->TraceDestination(point, point - down);
            return ground;
        };
        auto ground = probe(above);
        const auto hasSupport = [minRouteUp](const auto& sample) { return sample && sample->Normal.fZ >= minRouteUp; };
        if (exactLanding && !hasSupport(ground) && surface.Point.fZ <= above.fZ && surface.Point.fZ >= above.fZ - down.fZ)
            ground = surface;
        if (!exactLanding && !hasSupport(ground)) {
            // A narrow seam can be unsupported at the center while still
            // supporting the walking capsule just to either side.
            const auto crossTrack = heading % hsVector3(0.f, 0.f, 1.f);
            for (const float width : { std::min(.2f, fRadius * .25f), std::min(.45f, fRadius * .5f) }) {
                const auto offset = crossTrack * width;
                for (const auto& point : { above + offset, above - offset }) {
                    auto neighbor = probe(point);
                    if (!hasSupport(neighbor))
                        continue;
                    const auto lateral = neighbor->Point - above;
                    const float z = neighbor->Point.fZ + (neighbor->Normal.fX * lateral.fX +
                                                         neighbor->Normal.fY * lateral.fY) / neighbor->Normal.fZ;
                    if (z < above.fZ - down.fZ || z > above.fZ)
                        continue;
                    neighbor->Point.Set(above.fX, above.fY, z);
                    ground = std::move(neighbor);
                    break;
                }
                if (hasSupport(ground))
                    break;
            }
        }
        if (!ground || ground->Normal.fZ < minRouteUp)
            return "a gap or steep face on the route";

        hsPoint3 next = ground->Point;
        next.fZ = footHeight(*ground);
        if (const auto* failure = traceClearance(previous.fFeet, next, heading, stride))
            return failure;
        previous = { next, ground->Point.fZ };
        return nullptr;
    };
    const auto traceLeg = [&](RoutePoint& from, const hsPoint3& end, bool exactLanding,
                              std::vector<RoutePoint>* history = nullptr) -> const char* {
        const hsPoint3 startFeet = from.fFeet;
        const hsVector3 delta(end.fX - startFeet.fX, end.fY - startFeet.fY, 0.f);
        const float span = delta.Magnitude();
        if (span < .001f)
            return nullptr;
        const hsVector3 heading = delta / span;
        const int segments = static_cast<int>(std::ceil(span / kGroundSampleSpacing));
        const float stride = span / segments;
        for (int i = 1; i <= segments; ++i) {
            if (const auto* failure = traceStep(from, startFeet + heading * (stride * i), heading, stride,
                                                exactLanding && i == segments))
                return failure;
            if (history)
                history->push_back(from);
        }
        return nullptr;
    };

    const auto hasClearLanding = [&](const hsPoint3& foot) {
        if (route && route->DistanceFromBoundary(foot) < 0.f)
            return false;
        const auto [capsule, pose] = IGetCapsule(foot);
        auto overlapQuery = query;
        overlapQuery.flags |= physx::PxQueryFlag::eNO_BLOCK;
        physx::PxOverlapBufferN<1> overlap;
        if (!route)
            return !scene->overlap(capsule, pose, overlap, overlapQuery, &filter);
        auto localPose = pose;
        localPose.p = plPXConvert::Point(route->fToDestination * plPXConvert::Point(pose.p));
        return !route->fDestinationScene->overlap(capsule, localPose, overlap, overlapQuery, &filter);
    };
    const auto traceJump = [&](RoutePoint& from, hsPoint3 above, const plControllerHitRecord* target) {
        const hsVector3 delta(above.fX - from.fFeet.fX, above.fY - from.fFeet.fY, 0.f);
        const float span = delta.Magnitude();
        if (span < kGroundSampleSpacing || span > kMaxJumpReach)
            return false;
        above.fZ = from.fGroundHeight + kJumpRise;
        auto below = above;
        below.fZ = std::min(surface.Point.fZ, from.fGroundHeight - kShallowJumpDrop) - kFloorClearance;
        const auto support = target ? std::optional(*target) : TraceTeleportSegment(above, below);
        if (!support || support->Normal.fZ < minUp)
            return false;
        const float height = support->Point.fZ - from.fGroundHeight;
        if (height > kJumpRise || span > kJumpReach + std::max(0.f, -height) * kJumpReachPerFootDown)
            return false;

        // A level landing across a real gap can be jumpable. A solid wall
        // between two pieces of continuous floor still needs a walking route.
        if (std::abs(height) <= step) {
            const float lowerFloor = std::min(from.fGroundHeight, support->Point.fZ);
            const float probeStart = from.fGroundHeight + kJumpRise;
            bool foundGap = false;
            const int probes = static_cast<int>(std::ceil(span));
            for (int i = 1; i < probes && !foundGap; ++i) {
                auto probe = from.fFeet + delta * (static_cast<float>(i) / probes);
                probe.fZ = probeStart;
                auto limit = probe;
                limit.fZ = lowerFloor - 1.5f;
                const bool arrived = route && route->DistanceFromBoundary(probe) >= 0.f;
                const auto floor = arrived ? route->TraceDestination(probe, limit) : TraceTeleportSegment(probe, limit);
                foundGap = !floor || floor->Normal.fZ < minRouteUp;
            }
            if (!foundGap)
                return false;
        }

        auto landing = support->Point;
        landing.fZ = footHeight(*support);
        if (!hasClearLanding(landing))
            return false;
        const auto finish = [&] {
            from = { landing, support->Point.fZ };
            return true;
        };
        const int segments = static_cast<int>(std::ceil(span / kGroundSampleSpacing));
        const hsVector3 travel(&landing, &from.fFeet);
        const auto hasClearFlight = [&](const auto& verticalOffset) {
            auto previous = from.fFeet;
            for (int i = 1; i <= segments; ++i) {
                const float t = static_cast<float>(i) / segments;
                auto next = from.fFeet + travel * t;
                next.fZ = i == segments ? landing.fZ : from.fFeet.fZ + verticalOffset(t);
                const hsVector3 segment(&next, &previous);
                const float length = segment.Magnitude();
                const auto [capsule, pose] = routeCapsule(previous);
                if (next.fZ > from.fFeet.fZ + kJumpRise ||
                    sweepHits(capsule, pose, plPXConvert::Vector(segment / length), length))
                    return false;
                previous = next;
            }
            return true;
        };
        if (height >= -kShallowJumpDrop) {
            if (landing.fZ <= from.fFeet.fZ + kJumpRise && !traceClearance(from.fFeet, landing, delta / span, span))
                return finish();
            for (const float lift : { .8f, 1.6f, 2.4f, 3.2f }) {
                if (hasClearFlight([&](float t) { return travel.fZ * t + 4.f * lift * t * (1.f - t); }))
                    return finish();
            }
        } else {
            // A long descent needs a real falling trajectory. Interpolating
            // straight toward the landing cuts into the takeoff ledge.
            constexpr float gravity = kGravityMagnitude;
            constexpr float terminalSpeed = gravity;
            const float drop = -travel.fZ;
            for (const float launchSpeed : { 0.f, 8.f, 16.f }) {
                const float terminalTime = (launchSpeed + terminalSpeed) / gravity;
                const float terminalHeight = terminalTime * (launchSpeed - .5f * gravity * terminalTime);
                const float flightTime = drop + terminalHeight > 0.f
                    ? terminalTime + (drop + terminalHeight) / terminalSpeed
                    : (launchSpeed + std::sqrt(launchSpeed * launchSpeed + 2.f * gravity * drop)) / gravity;
                if (flightTime > plAvBrainHuman::kAirTimePanicThreshold)
                    continue;
                if (hasClearFlight([&](float fraction) {
                    const float elapsed = flightTime * fraction;
                    return elapsed <= terminalTime ? elapsed * (launchSpeed - .5f * gravity * elapsed)
                                                   : terminalHeight - terminalSpeed * (elapsed - terminalTime);
                }))
                    return finish();
            }
        }
        return false;
    };

    RoutePoint direct{ start, start.fZ };
    std::vector<RoutePoint> prefix{ direct };
    if (const auto* failure = traceLeg(direct, surface.Point, true, &prefix)) {
        const auto directBlocker = routeBlocker;
        if (route) {
            // The avatar can jump across a detector seam even when a walking
            // step at that seam has no support. Check both physics scenes.
            for (auto takeoff : { direct, prefix.front() }) {
                if (traceJump(takeoff, surface.Point, &surface))
                    return takeoff.fFeet;
            }
        }
        const bool crossed = route && route->DistanceFromBoundary(direct.fFeet) >= 0.f;
        if (route && !crossed)
            return reject(failure, directBlocker);
        const float blockedAt = hsVector3(&direct.fFeet, &start) * direction;
        const size_t backtrack = static_cast<size_t>(std::ceil(3.f * fRadius / kGroundSampleSpacing));
        auto entryIndex = prefix.size() - 1 - std::min(prefix.size() - 1, backtrack);
        if (crossed) {
            while (route->DistanceFromBoundary(prefix[entryIndex].fFeet) < 0.f)
                ++entryIndex;
        }
        const auto& entry = prefix[entryIndex];
        // In a doorway the hand may already be lined up with an opening that
        // lies off the straight route from the avatar's feet.
        auto aligned = prefix.front();
        bool found = !route && !traceLeg(aligned, aimOrigin, false) && !traceLeg(aligned, surface.Point, true) &&
            std::abs(aligned.fGroundHeight - surface.Point.fZ) <= kFloorClearance;
        if (found)
            direct = aligned;

        // Allow one jump across the blocked section, then walk the rest of
        // the way if the landing is short of the selected destination.
        for (const auto& takeoff : { direct, entry }) {
            if (route || found)
                break;
            for (float ahead = 2.f; ahead <= kMaxJumpReach; ahead += 2.f) {
                const float along = std::min(distance, blockedAt + ahead);
                const bool atTarget = along == distance;
                const auto touchdown = start + direction * along;
                auto route = takeoff;
                if (traceJump(route, touchdown, atTarget ? &surface : nullptr) &&
                    !traceLeg(route, surface.Point, true) &&
                    std::abs(route.fGroundHeight - surface.Point.fZ) <= kFloorClearance) {
                    direct = route;
                    found = true;
                    break;
                }
                if (atTarget)
                    break;
            }
        }

        if (!found) {
            // Each edge is a capsule-checked walking step. Backward and
            // lateral steps let the avatar line up with a nearby opening.
            constexpr float kCell = .30f;
            constexpr int kBackCells = 14;
            constexpr int kSideCells = 18;
            constexpr int kColumns = 2 * kSideCells + 1;
            constexpr int kBudget = 192;
            struct Cell
            {
                int fForward;
                int fSide;
                RoutePoint fRoute;
                float fCost;
                float fScore;

                bool operator<(const Cell& other) const { return fScore > other.fScore; }
            };
            const float entryAlong = hsVector3(&entry.fFeet, &start) * direction;
            const float searchEnd = std::min(distance + 3.f, blockedAt + 8.f);
            const float rejoinAt = std::min(distance - kCell, blockedAt + 2.f * fRadius);
            const int lastRow = static_cast<int>(std::ceil((searchEnd - entryAlong) / kCell));
            const auto sideways = direction % hsVector3(0.f, 0.f, 1.f);
            const auto index = [kBackCells, kColumns, kSideCells](int forward, int side) {
                return (forward + kBackCells) * kColumns + side + kSideCells;
            };
            std::vector<float> bestCost((lastRow + kBackCells + 1) * kColumns,
                                        std::numeric_limits<float>::infinity());
            bestCost[index(0, 0)] = 0.f;
            std::priority_queue<Cell> frontier;
            frontier.push({ 0, 0, entry, 0.f, 0.f });
            constexpr int moves[][2]{
                {1, 0}, {1, -1}, {1, 1}, {0, -1}, {0, 1}, {-1, 0}, {-1, -1}, {-1, 1}
            };
            for (int expanded = 0; expanded < kBudget && !frontier.empty();) {
                const auto cell = frontier.top();
                frontier.pop();
                if (cell.fCost > bestCost[index(cell.fForward, cell.fSide)])
                    continue;
                ++expanded;
                const float along = std::min(searchEnd, entryAlong + cell.fForward * kCell);
                auto rejoin = cell.fRoute;
                // A lateral step before the jam can already put the entire
                // remaining leg through the opening at a better angle.
                if ((along >= rejoinAt || (cell.fSide != 0 && along + 2.f * fRadius >= blockedAt)) &&
                    !traceLeg(rejoin, surface.Point, true) &&
                    std::abs(rejoin.fGroundHeight - surface.Point.fZ) <= kFloorClearance) {
                    direct = rejoin;
                    found = true;
                    break;
                }
                for (const auto& move : moves) {
                    const int forward = cell.fForward + move[0];
                    const int side = cell.fSide + move[1];
                    if (forward < -kBackCells || forward > lastRow || std::abs(side) > kSideCells)
                        continue;
                    const float progress = std::min(searchEnd, entryAlong + forward * kCell);
                    const float across = side * kCell;
                    const float cost = cell.fCost + std::hypot(progress - along, move[1] * kCell);
                    auto& savedCost = bestCost[index(forward, side)];
                    if (cost >= savedCost)
                        continue;
                    const auto point = start + direction * progress + sideways * across;
                    // Once the direct route has crossed the actual doorway,
                    // a detour can only continue on the destination side.
                    if (route && route->DistanceFromBoundary(point) < 0.f)
                        continue;
                    auto neighbor = cell.fRoute;
                    if (!traceLeg(neighbor, point, false)) {
                        savedCost = cost;
                        const float remaining = std::hypot(distance - progress, across);
                        frontier.push({ forward, side, neighbor, cost + 1.25f * remaining });
                    }
                }
            }
        }
        if (!found)
            return reject(failure, directBlocker);
    }
    if (std::abs(direct.fGroundHeight - surface.Point.fZ) > kFloorClearance)
        return reject("the landing being on a different surface");

    if (!hasClearLanding(direct.fFeet))
        return reject("avatar clearance at the landing");
    return direct.fFeet;
}

std::optional<hsPoint3> plPXPhysicalControllerCore::FindTeleportDrop(const hsPoint3& end, float dropDepth,
                                                                     bool canPanicLink,
                                                                     bool requireLinkRegion) const
{
    return IFindTeleportDrop(end, dropDepth, canPanicLink, requireLinkRegion, nullptr);
}

std::optional<hsPoint3> plPXPhysicalControllerCore::IFindTeleportDrop(const hsPoint3& end, float dropDepth,
                                                                      bool canPanicLink,
                                                                      bool requireLinkRegion,
                                                                      const SubworldRoute* route) const
{
    const auto start = plPXConvert::ExtPoint(fController->getFootPosition());
    const hsVector3 horizontal(end.fX - start.fX, end.fY - start.fY, 0.f);
    const float span = horizontal.Magnitude();
    if (span < fRadius)
        return std::nullopt;

    auto* scene = fController->getScene();
    plPXControllerFilterCallback filter;
    const auto query = WalkingQueryFilter();

    const hsPoint3 destination = start + horizontal;
    plPXTeleportPathFilter linkFilter(canPanicLink);
    const auto detectorQuery = WalkingQueryFilter(1 << plSimDefs::kGroupDetector);
    enum class Fall { Clear, Blocked, Link };
    const auto traceFall = [&](const hsPoint3& from, float depth, bool switched, bool enteredScene) {
        if (depth <= .001f)
            return Fall::Clear;
        const auto& fallScene = switched ? *route->fDestinationScene : *scene;
        const auto [capsule, pose] = IGetCapsule(switched ? route->fToDestination * from : from);
        const physx::PxVec3 down(0.f, 0.f, -1.f);
        physx::PxSweepBuffer region;
        const bool links = fallScene.sweep(capsule, pose, down, depth, region,
                                          physx::PxHitFlag::eDEFAULT, detectorQuery, &linkFilter);
        // An overlap is only a prospective link when entering a different
        // scene during the fall. Otherwise the avatar already occupies it.
        if (links && region.block.distance <= 0.f && !enteredScene)
            return Fall::Blocked;
        const float solidDepth = links ? std::max(.001f, region.block.distance) : depth;
        physx::PxSweepBuffer floor;
        if (fallScene.sweep(capsule, pose, down, solidDepth, floor, physx::PxHitFlag::eDEFAULT, query, &filter))
            return Fall::Blocked;
        return links ? Fall::Link : Fall::Clear;
    };

    const float offset = route ? route->DistanceFromBoundary(destination) : -1.f;
    const bool startsInDestination = offset >= 0.f;
    float sourceDepth = dropDepth;
    if (route && !startsInDestination && route->fDirection.fZ < -.001f)
        sourceDepth = std::min(dropDepth, offset / route->fDirection.fZ);
    auto fall = traceFall(destination, sourceDepth, startsInDestination, startsInDestination);
    if (fall == Fall::Clear && sourceDepth < dropDepth)
        fall = traceFall(destination - hsVector3(0.f, 0.f, sourceDepth), dropDepth - sourceDepth, true, true);
    if (fall == Fall::Blocked || ((requireLinkRegion || !canPanicLink) && fall != Fall::Link))
        return std::nullopt;

    auto [capsule, pose] = IGetCapsule(start);
    const float soleLift = std::min(fController->getStepOffset(), capsule.halfHeight);
    capsule.halfHeight -= soleLift * .5f;
    pose.p.z += soleLift * .5f;
    const auto heading = horizontal / span;
    const auto axis = plPXConvert::Vector(heading);
    float sourceSpan = span;
    if (startsInDestination) {
        const float slope = route->fDirection * heading;
        if (slope <= .001f)
            return std::nullopt;
        sourceSpan = std::max(0.f, span - offset / slope);
    }
    const auto blocked = [&](const physx::PxScene& pathScene, const physx::PxTransform& from,
                             const physx::PxVec3& direction, float length) {
        physx::PxSweepBuffer obstruction;
        return length > .001f && pathScene.sweep(capsule, from, direction, length, obstruction,
                                                physx::PxHitFlag::eDEFAULT, query, &filter);
    };
    if (blocked(*scene, pose, axis, sourceSpan))
        return std::nullopt;
    if (startsInDestination) {
        pose.p = plPXConvert::Point(route->fToDestination * plPXConvert::Point(pose.p + axis * sourceSpan));
        if (blocked(*route->fDestinationScene, pose, plPXConvert::Vector(route->fToDestination * heading), span - sourceSpan))
            return std::nullopt;
    }

    return destination;
}

std::optional<plPhysicalControllerCore::LadderTeleport> plPXPhysicalControllerCore::FindTeleportLadder(
    const hsPoint3& origin, const hsVector3& forward, bool logFailure) const
{
    constexpr float kAimRange = 24.f;
    constexpr float kApproachRange = 16.f;
    const auto feet = plPXConvert::ExtPoint(fController->getFootPosition());
    auto* scene = fController->getScene();
    const auto* subworld = GetSubworldCI();
    class LadderFilter : public plPXControllerFilterCallback
    {
        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& data,
                                              const physx::PxShape* shape,
                                              const physx::PxRigidActor* actor,
                                              physx::PxHitFlags& flags) override
        {
            if (plPXControllerFilterCallback::preFilter(data, shape, actor, flags) == physx::PxQueryHitType::eNONE)
                return physx::PxQueryHitType::eNONE;
            return GetLadderEntry(*actor) ? physx::PxQueryHitType::eTOUCH : physx::PxQueryHitType::eNONE;
        }
    } ladderFilter;
    struct End
    {
        plPXTeleportLadderEntry fEntry;
        hsPoint3 fSeek;
        hsVector3 fInward;
        const physx::PxShape* fShape;
        physx::PxTransform fPose;
        physx::PxScene* fScene;
        plKey fWorld;

        plKey GetKey() const { return fEntry.fNative ? fEntry.fNative->GetKey() : fEntry.fScripted->GetKey(); }
        const std::vector<plKey>* GetGuards() const
        {
            if (fEntry.fScripted)
                return &fEntry.fScripted->GetVRTeleportLadderGuards();
            return nullptr;
        }
    };
    const auto detectorQuery = WalkingQueryFilter(1 << plSimDefs::kGroupDetector);
    const auto collectEnds = [&](const hsPoint3& center, const physx::PxVec3& halfExtents,
                                 physx::PxScene* detectorScene, const plCoordinateInterface* detectorWorld,
                                 const plKey& worldKey) {
        physx::PxOverlapBufferN<32> hits;
        detectorScene->overlap(physx::PxBoxGeometry(halfExtents), physx::PxTransform(plPXConvert::Point(center)),
                               hits, detectorQuery, &ladderFilter);
        std::vector<End> ends;
        for (physx::PxU32 i = 0; i < hits.getNbTouches(); ++i) {
            const auto& hit = hits.getTouch(i);
            const auto entry = GetLadderEntry(*hit.actor);
            if (!entry)
                continue;
            const auto* object = entry->fNative ? entry->fNative->GetTarget() : entry->fObject;
            const auto* coords = object ? object->GetCoordinateInterface() : nullptr;
            if (!coords)
                continue;
            auto seek = coords->GetLocalToWorld().GetTranslate();
            hsVector3 inward = entry->fNative ? entry->fNative->GetLadderView() : hsVector3(0.f, 0.f, 0.f);
            if (detectorWorld) {
                seek = detectorWorld->GetWorldToLocal() * seek;
                inward = detectorWorld->GetWorldToLocal() * inward;
            }
            inward.fZ = 0.f;
            if (entry->fNative) {
                if (inward.MagnitudeSquared() < .01f)
                    continue;
                inward.Normalize();
            }
            ends.push_back({ *entry, seek, inward, hit.shape, physx::PxShapeExt::getGlobalPose(*hit.shape, *hit.actor),
                             detectorScene, worldKey });
        }
        return ends;
    };
    const auto entries = collectEnds(feet, physx::PxVec3(kApproachRange, kApproachRange, 4.f), scene, subworld, fWorldKey);
    if (entries.empty())
        return std::nullopt;

    const auto obstruction = TraceTeleportSegment(origin, origin + forward * kAimRange);
    const float aimLimit = obstruction ? obstruction->Displacement + .15f : kAimRange;
    const auto rayDistance = [&](const physx::PxGeometry& geometry, const physx::PxTransform& pose, float limit) {
        physx::PxRaycastHit hit;
        if (physx::PxGeometryQuery::raycast(plPXConvert::Point(origin), plPXConvert::Vector(forward), geometry, pose,
                                           limit, physx::PxHitFlag::eDEFAULT, 1, &hit))
            return hit.distance;
        return std::numeric_limits<float>::infinity();
    };
    const hsVector3 up(0.f, 0.f, 1.f);
    plPXTeleportPathFilter pathFilter;
    auto landingQuery = WalkingQueryFilter(kWalkCollisionGroups | (1 << plSimDefs::kGroupDetector));
    landingQuery.flags |= physx::PxQueryFlag::eNO_BLOCK;
    const auto findStand = [&](const End& end, bool approaching) -> std::optional<hsPoint3> {
        const auto away = -end.fInward;
        const auto side = away % up;
        const auto towardAvatar = hsVector3(&feet, &end.fSeek);
        const float sideSign = approaching && towardAvatar * side < 0.f ? -1.f : 1.f;
        const auto preferredSide = side * sideSign;
        const float probeDepth = end.fEntry.fNative ? 2.5f : 4.f;
        // Crosswise exits can have walkable floor beside the trigger even
        // when the floor ends too close for a straight dismount.
        const auto angledAway = away * .258819f;
        const auto angledSide = preferredSide * .965926f;
        const hsVector3 headings[] = { away, angledAway + angledSide, angledAway - angledSide,
                                      preferredSide, -preferredSide };
        for (const auto& heading : headings) {
            for (float distance = fRadius + kContactOffset; distance <= 7.f; distance += .35f) {
                const auto stand = end.fSeek + heading * distance;
                const auto ground = TraceTeleportSegmentInScene(*end.fScene, stand + up * 2.f, stand - up * probeDepth);
                if (!ground || ground->Normal.fZ < fController->getSlopeLimit())
                    continue;
                const auto foot = ground->Point + up * (.08f + (fRadius + kContactOffset) * (1.f / ground->Normal.fZ - 1.f));
                const auto [capsule, pose] = IGetCapsule(foot);
                physx::PxOverlapBufferN<1> overlap;
                if (physx::PxGeometryQuery::overlap(capsule, pose, end.fShape->getGeometry().any(), end.fPose) ||
                    end.fScene->overlap(capsule, pose, overlap, landingQuery, &pathFilter))
                    continue;
                const auto chest = up * 2.f;
                if (TraceTeleportSegmentInScene(*end.fScene, end.fSeek + chest, foot + chest, end.GetGuards()))
                    break;
                if (approaching && hsVector3(&foot, &feet).MagnitudeSquared() > 1.f &&
                    !FindTeleportDestination(*ground, origin, false))
                    continue;
                return foot;
            }
        }
        return std::nullopt;
    };

    std::optional<LadderTeleport> result;
    float closestAim = std::numeric_limits<float>::infinity();
    for (auto entry : entries) {
        const hsVector3 fromFeet(&entry.fSeek, &feet);
        if (std::abs(fromFeet.fZ) > 4.f || fromFeet.MagnitudeSquared() > kApproachRange * kApproachRange)
            continue;
        std::optional<End> exit;
        if (const auto* native = entry.fEntry.fNative) {
            const float expectedHeight = 6.f + 2.f * native->GetLoops();
            const float sign = native->GetGoingUp() ? 1.f : -1.f;
            const auto exits = collectEnds(entry.fSeek + entry.fInward * 2.f + up * (sign * expectedHeight),
                                           physx::PxVec3(7.f, 7.f, 4.f), scene, subworld, fWorldKey);
            float bestScore = std::numeric_limits<float>::infinity();
            for (const auto& candidate : exits) {
                const auto* other = candidate.fEntry.fNative;
                if (!other || other->GetGoingUp() == native->GetGoingUp() ||
                    other->GetLoops() != native->GetLoops() || other->GetType() != native->GetType())
                    continue;
                const hsVector3 delta(&candidate.fSeek, &entry.fSeek);
                const float heightError = std::abs(delta.fZ * sign - expectedHeight);
                const hsVector3 offset(delta.fX, delta.fY, 0.f);
                if (delta.fZ * sign <= 0.f || heightError > 3.f ||
                    offset * entry.fInward < .5f || offset * candidate.fInward > -.5f ||
                    (entry.fInward * candidate.fInward) > -.5f)
                    continue;
                const float score = heightError + (offset - entry.fInward * 4.5f).Magnitude();
                if (score < bestScore) {
                    exit = candidate;
                    bestScore = score;
                }
            }
        } else {
            // Scripted ladder detectors can move along with their platforms.
            const auto& partnerKey = entry.fEntry.fScripted->GetVRTeleportLadderPartner();
            const auto* partner = plLogicModifier::ConvertNoRef(partnerKey->ObjectIsLoaded());
            if (!partner || partner->Disabled() || partner->GetVRTeleportLadderPartner() != entry.GetKey())
                continue;
            const auto* object = partner->GetTarget();
            const auto* coords = object ? object->GetCoordinateInterface() : nullptr;
            const auto* sim = object ? object->GetSimulationInterface() : nullptr;
            const auto* physical = sim ? sim->GetPhysical() : nullptr;
            if (!coords || !physical)
                continue;
            const auto exitWorldKey = physical->GetWorldKey();
            const auto* exitWorld = exitWorldKey ? plSceneObject::ConvertNoRef(exitWorldKey->ObjectIsLoaded()) : nullptr;
            const auto* exitCoords = exitWorld ? exitWorld->GetCoordinateInterface() : nullptr;
            auto* exitScene = plSimulationMgr::GetInstance()->GetPhysX()->FindScene(exitWorldKey);
            if (!exitScene || (exitWorldKey && !exitCoords))
                continue;
            const auto worldCenter = coords->GetLocalToWorld().GetTranslate();
            const auto center = exitCoords ? exitCoords->GetWorldToLocal() * worldCenter : worldCenter;
            const auto exits = collectEnds(center, physx::PxVec3(4.f), exitScene, exitCoords, exitWorldKey);
            for (const auto& candidate : exits) {
                if (candidate.fEntry.fScripted != partner)
                    continue;
                const auto seekInSource = subworld ? subworld->GetWorldToLocal() * worldCenter : worldCenter;
                const hsVector3 delta(&seekInSource, &entry.fSeek);
                hsVector3 offset(delta.fX, delta.fY, 0.f);
                if (std::abs(delta.fZ) < 2.f || offset.MagnitudeSquared() < .25f)
                    continue;
                offset.Normalize();
                entry.fInward = offset;
                exit = candidate;
                auto exitInward = subworld ? subworld->GetLocalToWorld() * -offset : -offset;
                if (exitCoords)
                    exitInward = exitCoords->GetWorldToLocal() * exitInward;
                exitInward.fZ = 0.f;
                exitInward.Normalize();
                exit->fInward = exitInward;
                break;
            }
        }
        if (!exit)
            continue;

        // The exporter stores the two approach directions but no key for
        // the rungs. The shaft lies between the two authored seek positions.
        auto exitSeek = exit->fSeek;
        const bool sameWorld = entry.fScene == exit->fScene;
        if (!sameWorld) {
            const auto* exitObject = exit->fEntry.fObject;
            exitSeek = exitObject->GetCoordinateInterface()->GetLocalToWorld().GetTranslate();
            if (subworld)
                exitSeek = subworld->GetWorldToLocal() * exitSeek;
        }
        const bool goingUp = exitSeek.fZ > entry.fSeek.fZ;
        const float climbHeight = std::abs(exitSeek.fZ - entry.fSeek.fZ);
        const auto shaft = entry.fSeek + (exitSeek - entry.fSeek) * .5f;
        const auto normal = plPXConvert::Vector(goingUp ? entry.fInward : -entry.fInward);
        const physx::PxTransform shaftPose(plPXConvert::Point(shaft),
            physx::PxShortestRotation(physx::PxVec3(1.f, 0.f, 0.f), normal));
        const physx::PxBoxGeometry shaftVolume(.85f, 1.6f, climbHeight * .5f);
        const auto guards = entry.GetGuards();
        float limit = aimLimit;
        if (guards && !guards->empty() && obstruction) {
            const auto unguarded = TraceTeleportSegmentInScene(*scene, origin, origin + forward * kAimRange, guards);
            limit = unguarded ? unguarded->Displacement + .15f : kAimRange;
        }
        const float aim = std::min(rayDistance(entry.fShape->getGeometry().any(), entry.fPose, limit),
                                   rayDistance(shaftVolume, shaftPose, limit));
        if (aim >= closestAim)
            continue;

        if (sameWorld) {
            const auto& lower = goingUp ? entry : *exit;
            auto lane = shaft - lower.fInward * 1.5f;
            lane.fZ = std::min(entry.fSeek.fZ, exitSeek.fZ) + .35f;
            auto laneTop = lane;
            laneTop.fZ = std::max(entry.fSeek.fZ, exitSeek.fZ) - .35f;
            if (auto obstruction = TraceTeleportSegmentInScene(*scene, lane, laneTop, guards)) {
                if (logFailure)
                    hsStatusMessageF("OpenXR movement: ladder shaft blocked by {}.", obstruction->PhysHit->GetName());
                continue;
            }
        }

        if (!findStand(entry, true)) {
            if (logFailure)
                hsStatusMessage("OpenXR movement: no clear approach to the ladder.");
            continue;
        }
        const auto dismount = findStand(*exit, false);
        if (!dismount) {
            if (logFailure)
                hsStatusMessage("OpenXR movement: no clear dismount from the ladder.");
            continue;
        }

        const auto away = -exit->fInward;
        closestAim = aim;
        result = LadderTeleport{ entry.GetKey(), exit->GetKey(), origin + forward * aim,
                                  *dismount, std::atan2(away.fX, -away.fY), exit->fWorld };
    }
    return result;
}

plPhysicalControllerCore::Collisions plPXPhysicalControllerCore::Move(const hsVector3& velocity,
                                                                      float delSecs,
                                                                      plSimDefs::Group simGroups)
{
    class plPXControllerFilterCallback : public physx::PxControllerFilterCallback
    {
    public:
        bool filter(const physx::PxController& a, const physx::PxController& b) override
        {
            // Characters never collide with one another.
            return false;
        }
    } controllerCallback;

    class plPXControllerQueryFilterCallback : public physx::PxQueryFilterCallback
    {
    public:
        physx::PxQueryHitType::Enum preFilter(const physx::PxFilterData& filterData,
                                              const physx::PxShape* shape,
                                              const physx::PxRigidActor* actor,
                                              physx::PxHitFlags& queryFlags) override
        {
            auto data = static_cast<plPXActorData*>(actor->userData);
            if (!data)
                return physx::PxQueryHitType::eNONE;

            // Disabled physicals aren't hit.
            if (data->GetPhysical() && data->GetPhysical()->GetProperty(plSimulationInterface::kDisable))
                return physx::PxQueryHitType::eNONE;
            // should never happen
            if (data->GetController())
                return physx::PxQueryHitType::eNONE;

            return physx::PxQueryHitType::eBLOCK;
        }

        physx::PxQueryHitType::Enum postFilter(const physx::PxFilterData& filterData,
                                               const physx::PxQueryHit& hit) override
        {
            return physx::PxQueryHitType::eBLOCK;
        }
    } queryCallback;

    // Stash this velocity for use in the hit report callback
    SetLinearVelocity(velocity);

    plPXFilterData filterData;
    // Always collide with detectors - they'll be converted into touches.
    filterData.SetGroups(simGroups);
    filterData.ToggleReportOn(plSimDefs::kGroupAvatar);
    physx::PxControllerFilters filters(&filterData, &queryCallback, &controllerCallback);

    hsVector3 displacement = velocity * delSecs;
    physx::PxControllerCollisionFlags result = fController->move(
        plPXConvert::Vector(displacement),
        0.001f,
        fSimLength,
        filters,
        nullptr
    );

    uint32_t col = 0;
    if (result.isSet(physx::PxControllerCollisionFlag::eCOLLISION_UP))
        col |= plPhysicalControllerCore::kTop;
    if (result.isSet(physx::PxControllerCollisionFlag::eCOLLISION_SIDES))
        col |= plPhysicalControllerCore::kSides;
    if (result.isSet(physx::PxControllerCollisionFlag::eCOLLISION_DOWN))
        col |= plPhysicalControllerCore::kBottom;
    return (Collisions)col;
}

// ==========================================================================

std::vector<plControllerHitRecord> plPXPhysicalControllerCore::ISweepMulti(const hsPoint3& origin,
                                                                           const hsVector3& dir,
                                                                           float distance,
                                                                           plSimDefs::Group simGroups) const
{
    auto [capsule, pose] = IGetCapsule(origin);
    plPXFilterData filterData;
    filterData.SetGroups(simGroups);
    physx::PxQueryFilterData queryFilter(filterData, physx::PxQueryFlag::eSTATIC |
                                                     physx::PxQueryFlag::eDYNAMIC |
                                                     physx::PxQueryFlag::ePREFILTER |
                                                     physx::PxQueryFlag::eNO_BLOCK);
    std::vector<plControllerHitRecord> results;

    class plPXSweepHitCallback : public physx::PxSweepCallback
    {
        decltype(results)& fHits;
        physx::PxSweepHit fHitBuf[10];

    public:
        plPXSweepHitCallback(decltype(results)& vec)
            : fHits(vec), physx::PxSweepCallback(fHitBuf, std::size(fHitBuf))
        { }

        physx::PxAgain processTouches(const physx::PxSweepHit* buffer, physx::PxU32 nbHits) override
        {
            fHits.reserve(fHits.size() + nbHits);
            for (size_t i = 0; i < nbHits; ++i) {
                const physx::PxSweepHit& hit = buffer[i];
                auto hitActor = static_cast<plPXActorData*>(hit.actor->userData);
                fHits.emplace_back(hitActor->GetPhysical()->GetKey(),
                                   plPXConvert::Point(hit.position),
                                   plPXConvert::Vector(hit.normal),
                                   plPXConvert::Vector(hit.normal),
                                   hit.distance);
            }
            return true;
        }
    } hitCallback(results);

    plPXControllerFilterCallback filterCallback;
    fController->getScene()->sweep(capsule, pose, plPXConvert::Vector(dir), distance, hitCallback,
                                   (physx::PxHitFlag::ePOSITION |
                                    physx::PxHitFlag::eNORMAL |
                                    physx::PxHitFlag::eASSUME_NO_INITIAL_OVERLAP),
                                   queryFilter, &filterCallback);
    return results;
}

std::optional<plControllerHitRecord> plPXPhysicalControllerCore::ISweepSingle(const hsPoint3& origin,
                                                                              const hsVector3& dir,
                                                                              float distance,
                                                                              plSimDefs::Group simGroups) const
{
    auto [capsule, pose] = IGetCapsule(origin);
    plPXFilterData filterData;
    filterData.SetGroups(simGroups);
    physx::PxQueryFilterData queryFilter(filterData, physx::PxQueryFlag::eSTATIC |
                                                     physx::PxQueryFlag::eDYNAMIC |
                                                     physx::PxQueryFlag::ePREFILTER);

    physx::PxSweepBuffer buf(nullptr, 0);
    plPXControllerFilterCallback filterCallback;
    fController->getScene()->sweep(capsule, pose, plPXConvert::Vector(dir), distance, buf,
                                   (physx::PxHitFlag::ePOSITION |
                                    physx::PxHitFlag::eNORMAL |
                                    physx::PxHitFlag::eASSUME_NO_INITIAL_OVERLAP),
                                   queryFilter, &filterCallback);

    std::optional<plControllerHitRecord> retval;
    if (buf.hasBlock) {
        retval.emplace(static_cast<plPXActorData*>(buf.block.actor->userData)->GetPhysical()->GetKey(),
                       plPXConvert::Point(buf.block.position),
                       plPXConvert::Vector(buf.block.normal),
                       plPXConvert::Vector(buf.block.normal),
                       buf.block.distance);
    }
    return retval;
}

std::vector<plControllerHitRecord> plPXPhysicalControllerCore::SweepMulti(const hsPoint3& startPos,
                                                                          const hsPoint3& endPos,
                                                                          plSimDefs::Group simGroups) const
{
    hsVector3 displacement = (hsVector3)(endPos - startPos);
    float magnitude = displacement.Magnitude();
    displacement.Normalize();
    return ISweepMulti(startPos, displacement, magnitude, simGroups);
}

std::optional<plControllerHitRecord> plPXPhysicalControllerCore::SweepSingle(const hsPoint3& startPos,
                                                                             const hsPoint3& endPos,
                                                                             plSimDefs::Group simGroups) const
{
    hsVector3 displacement = (hsVector3)(endPos - startPos);
    float magnitude = displacement.Magnitude();
    displacement.Normalize();
    return ISweepSingle(startPos, displacement, magnitude, simGroups);
}


// ==========================================================================

void plPXPhysicalControllerCore::LeaveAge()
{
    SetPushingPhysical(nullptr);
    SetSubworld(nullptr);
}

plDrawableSpans* plPXPhysicalControllerCore::CreateProxy(hsGMaterial* mat, std::vector<uint32_t>& idx, plDrawableSpans* addTo)
{
    plDrawableSpans* myDraw = addTo;
    bool blended = ((mat->GetLayer(0)->GetBlendFlags() & hsGMatState::kBlendMask));

    // Remember the offset and skins.
    hsPoint3 footOffset = IGetCapsulePos({ 0.f, 0.f, 0.f });
    myDraw = plDrawableGenerator::GenerateCapsuleDrawable(footOffset, fRadius + .1f, fHeight + 1.f,
                                                          mat, fLastGlobalLoc, blended, nullptr,
                                                          &idx, myDraw);

    return myDraw;
}

// ==========================================================================

void plPXPhysicalControllerCore::Apply(float delSecs)
{
    plPXPhysicalControllerCore* controller;
    int numControllers = gControllers.size();
    for (int i = 0; i < numControllers; ++i)
    {
        controller = gControllers[i];

#ifndef PLASMA_EXTERNAL_RELEASE
        controller->fDbgCollisionInfo.clear();
#endif

        auto findIt = gInvalidCacheWorlds.find(controller->fWorldKey);
        if (findIt != gInvalidCacheWorlds.end())
            controller->fController->invalidateCache();

        controller->IApply(delSecs);
    }

    gInvalidCacheWorlds.clear();
}

void plPXPhysicalControllerCore::Update(int numSubSteps, float alpha)
{
    plPXPhysicalControllerCore* controller;
    int numControllers = gControllers.size();
    for (int i = 0; i < numControllers; ++i)
    {
        controller = gControllers[i];

        controller->IUpdate(numSubSteps, alpha);
        controller->ISynchProxy();
        controller->IChangePhysicalOwnership();

#ifndef PLASMA_EXTERNAL_RELEASE
        if (fDebugDisplay)
            controller->IDrawDebugDisplay(i);
#endif
    }
}

void plPXPhysicalControllerCore::UpdateNonPhysical(float alpha)
{
    plPXPhysicalControllerCore* controller;
    int numControllers = gControllers.size();
    for (int i = 0; i < numControllers; ++i)
    {
        controller = gControllers[i];
        controller->IUpdateNonPhysical(alpha);
        controller->ISynchProxy();

#ifndef PLASMA_EXTERNAL_RELEASE
        if (fDebugDisplay)
            controller->IDrawDebugDisplay(i);
#endif
    }
}

void plPXPhysicalControllerCore::InvalidateCache(plKey world)
{
    gInvalidCacheWorlds.emplace(std::move(world));
}

// ==========================================================================

void plPXPhysicalControllerCore::ISynchProxy()
{
    if (fProxyGen) {
        hsMatrix44 w2l;
        fLastGlobalLoc.GetInverse(&w2l);
        fProxyGen->SetTransform(fLastGlobalLoc, w2l);
    }
}

void plPXPhysicalControllerCore::IChangePhysicalOwnership()
{
    if (!(fLOSDB & plSimDefs::kLOSDBLocalAvatar)) {
        fHitObjects.clear();
        return;
    }

    for (const auto& i : fHitObjects) {
        plPXPhysical* obj = plPXPhysical::ConvertNoRef(i->ObjectIsLoaded());
        obj->SetNetGroupConstant(plNetGroup::kNetGroupLocalPhysicals);

        plSetNetGroupIDMsg* setNetGroupID = new plSetNetGroupIDMsg;
        setNetGroupID->fId = plNetGroup::kNetGroupRemotePhysicals;
        setNetGroupID->SetBCastFlag(plMessage::kNetPropagate | plMessage::kNetForce);
        setNetGroupID->SetBCastFlag(plMessage::kLocalPropagate, false);
        setNetGroupID->Send(i);

        plSimulationMgr::GetInstance()->ConsiderSynch(obj, nullptr);
    }
    fHitObjects.clear();
}

// ==========================================================================

hsPoint3 plPXPhysicalControllerCore::IGetCapsulePos(const hsPoint3& footPos,
                                                    const hsVector3& upDir) const
{
    return footPos + (upDir * (kContactOffset + fRadius + fHeight * 0.5f));
}

hsPoint3 plPXPhysicalControllerCore::IGetCapsuleFoot(const hsPoint3& capPos,
                                                     const hsVector3& upDir) const
{
    return capPos - (upDir * (kContactOffset + fRadius + fHeight * 0.5f));
}

physx::PxTransform plPXPhysicalControllerCore::IGetCapsulePose(const hsPoint3& pos, const hsVector3& upDir) const
{
    // Just want to rotate the capsule 90deg along a non-Z axis so it stands up.
    // Gravity/up should be fixed using the body's global pose.
    return physx::PxTransform(
        plPXConvert::Point(IGetCapsulePos(pos, upDir)),
        physx::PxShortestRotation(
            physx::PxVec3(1.f, 0.f, 0.f),
            plPXConvert::Vector(upDir)
        )
    );
}

std::tuple<physx::PxCapsuleGeometry, physx::PxTransform> plPXPhysicalControllerCore::IGetCapsule(const hsPoint3& pos) const
{
    physx::PxShape* shape;
    fController->getActor()->getShapes(&shape, 1);
    physx::PxCapsuleGeometry capsule;
    shape->getCapsuleGeometry(capsule);
    capsule.radius += kContactOffset;
    return std::make_tuple(
        capsule,
        IGetCapsulePose(
            pos,
            plPXConvert::Vector(fController->getUpDirection())
        )
    );
}

// ==========================================================================

void plPXPhysicalControllerCore::ICreateController(const hsPoint3& pos)
{
    plPXSimulation* sim = plSimulationMgr::GetInstance()->GetPhysX();

    physx::PxCapsuleControllerDesc desc;
    desc.position = plPXConvert::ExtPoint(IGetCapsulePos(pos));
    desc.upDirection = { 0.f, 0.f, 1.f };
    desc.slopeLimit = std::cos(hsDegreesToRadians(kSlopeLimit));
    desc.contactOffset = kContactOffset;
    desc.stepOffset = kStepOffset;
    desc.reportCallback = &s_HitReport;
    desc.behaviorCallback = fBehaviorCallback.get();
    desc.nonWalkableMode = physx::PxControllerNonWalkableMode::ePREVENT_CLIMBING;
    desc.userData = new plPXActorData(this);
    desc.height = fHeight;
    desc.radius = fRadius;
    desc.climbingMode = physx::PxCapsuleClimbingMode::eCONSTRAINED;

    IDeleteController();
    fController = sim->CreateCharacterController(desc, fWorldKey);
    plPXFilterData::Initialize(fController->getActor(), plSimDefs::kGroupAvatar, 0, fLOSDB, fFlags);
    fController->getActor()->userData = desc.userData;

    fFlags &= ~kSeeking;

    // Create proxy for the debug display
    // local avatar is light purple and transparent
    fProxyGen = new plPhysicalProxy({ 0.f, 0.f, 0.f, 1.f }, { .2f, .1f, .2f, 1.f }, .8f);
    fProxyGen->Init(this);
}

void plPXPhysicalControllerCore::IDeleteController()
{
    delete fProxyGen;
    fProxyGen = nullptr;

    if (fController) {
        plPXActorData* actor = static_cast<plPXActorData*>(fController->getUserData());
        fController->setUserData(nullptr);
        fController->getActor()->userData = nullptr;
        plSimulationMgr::GetInstance()->GetPhysX()->RemoveFromWorld(fController);
        fController = nullptr;
        delete actor;
    }
}

// ==========================================================================

plKey plPXPhysicalControllerCore::GetGround() const
{
    physx::PxControllerState state;
    fController->getState(state);
    if (state.touchedActor != nullptr) {
        plPXActorData* actor = static_cast<plPXActorData*>(state.touchedActor->userData);
        if (actor)
            return actor->GetPhysical()->GetKey();
    }
    return {};
}

void plPXPhysicalControllerCore::AddContact(plPXPhysical* phys, const hsPoint3& pos,
                                            const hsVector3& normal, const hsVector3& dir,
                                            float length)
{
    fMovementStrategy->AddContact(phys, pos, normal);

#ifndef PLASMA_EXTERNAL_RELEASE
    fDbgCollisionInfo.emplace_back(phys->GetKey(), pos, normal, dir, length);
#endif

    // If this is a Plasma dynamic, we may need to take ownership of it.
    if (phys->IsDynamic() &&
        !phys->IsLocallyOwned() &&
        !phys->GetProperty(plSimulationInterface::kNoOwnershipChange)) {
        fHitObjects.insert(phys->GetKey());
    }
}

#ifndef PLASMA_EXTERNAL_RELEASE
#include "pnNetCommon/plNetApp.h"
#include "plPipeline/plDebugText.h"

void plPXPhysicalControllerCore::IDrawDebugDisplay(int controllerIdx)
{
    plDebugText& debugTxt = plDebugText::Instance();
    ST::string debugString;
    int lineHeight = debugTxt.GetFontSize() + 4;
    int x = 10;     // Initial draw position
    static int y = 10;
    if (controllerIdx == 0) {
        y = 10;
        debugString = ST::format("Controller Count: {}", gControllers.size());
        debugTxt.DrawString(x, y, debugString);
        y += lineHeight;
    }

    const auto& controller = gControllers[controllerIdx];
    ST::string playerName = plNetClientApp::GetInstance()->GetPlayerName(controller->fOwner);

    debugString = ST::format("Controller #{} [Name: {}] [Ground: {}] [Subworld: {}] [Enabled: {}]",
                             controllerIdx + 1,
                             playerName.empty() ? controller->fOwner->GetName() : playerName,
                             controller->GetGround() ? controller->GetGround()->GetName() : "(none)",
                             controller->fWorldKey ? controller->fWorldKey->GetName() : "(main world)",
                             IsEnabled());
    debugTxt.DrawString(x, y, debugString);
    y += lineHeight;

    for (const auto& i : fDbgCollisionInfo) {
        float angle = hsRadiansToDegrees(acos(i.Normal * hsVector3(0.f, 0.f, 1.f)));
        debugString = ST::format(
            "\tCollision: {}, Normal: ({.2f}, {.2f}, {.2f}), Angle({.1f}), "
            "Direction: ({.2f}, {.2f}, {.2f}), Length({.2f})",
            i.PhysHit->GetName(),
            i.Normal.fX, i.Normal.fY, i.Normal.fZ, angle,
            i.Direction.fX, i.Direction.fY, i.Direction.fZ,
            i.Displacement
        );
        debugTxt.DrawString(x, y, debugString);
        y += lineHeight;
    }
}
#endif // PLASMA_EXTERNAL_RELEASE
