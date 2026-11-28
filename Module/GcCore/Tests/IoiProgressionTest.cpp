// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Tests the IOI bot weapon table, trooper kit classes, and per-team weapon tier decisions.

#include "Check.h"

#include <GcCore/IoiProgression.h>

#include <set>

using namespace Kyber::GcCore;

using Kind = IoiWeaponChoice::Kind;

GC_TEST(IoiWeaponTableHasUniqueIdsAndValidTiers)
{
    std::set<uint32_t> ids;
    for (const IoiBotWeapon& weapon : IoiBotWeapons())
    {
        GC_CHECK(ids.insert(weapon.abilityId).second);
        GC_CHECK(weapon.trooperClass >= 1 && weapon.trooperClass <= 4);
        GC_CHECK(weapon.gunTier >= 1 && weapon.gunTier <= kIoiMaxGunTier);
        GC_CHECK(weapon.attTier >= 0 && weapon.attTier <= kIoiMaxAttachmentTier);
    }
    GC_CHECK_EQ(ids.size(), size_t{ 27 });
    GC_CHECK(FindIoiBotWeapon(524339041u) != nullptr);
    GC_CHECK(FindIoiBotWeapon(1u) == nullptr);
}

GC_TEST(TrooperKitsClassifyByGameplayIdThenName)
{
    GC_CHECK_EQ(ClassifyIoiTrooperKit(3599513324u, "").requiredCardRank, 2);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(1157766000u, "").trooperClass, 3);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(1157766000u, "").requiredCardRank, 3);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(0, "gp_heavy_ap-antivehicle").requiredCardRank, 3);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(0, "gp_officer_ap-disrupt").requiredCardRank, 2);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(0, "gp_specialist_ap").trooperClass, 4);
    GC_CHECK_EQ(ClassifyIoiTrooperKit(0, "kit_hero_rey").trooperClass, 0);
}

GC_TEST(UnrestrictedTeamsAndUnknownWeaponsKeepThePickup)
{
    GC_CHECK(ChooseIoiBotWeapon(524339041u, -1, -1).kind == Kind::Keep);
    GC_CHECK(ChooseIoiBotWeapon(42u, 0, 0).kind == Kind::Keep);
    GC_CHECK(ChooseIoiBotWeapon(1215812331u, 2, 0).kind == Kind::Keep);
}

GC_TEST(AttachmentLimitsDowngradeToTheSameGun)
{
    const IoiWeaponChoice ion = ChooseIoiBotWeapon(524339041u, 4, 1);
    GC_CHECK(ion.kind == Kind::Replace);
    GC_CHECK_EQ(ion.abilityId, 1215812331u);
    const IoiWeaponChoice specialist = ChooseIoiBotWeapon(990415960u, 4, 2);
    GC_CHECK(specialist.kind == Kind::Replace);
    GC_CHECK_EQ(specialist.abilityId, 170311263u);
    GC_CHECK(ChooseIoiBotWeapon(670976673u, 4, 1).kind == Kind::Block);
}

GC_TEST(GunLimitsBlockAtTierZeroOrPickALowerGunOfTheSameClass)
{
    GC_CHECK(ChooseIoiBotWeapon(1442458934u, 0, 3).kind == Kind::Block);
    const IoiWeaponChoice pick = ChooseIoiBotWeapon(1442458934u, 2, 0);
    GC_CHECK(pick.kind == Kind::PickCandidate);
    GC_CHECK(pick.candidates == (std::vector<uint32_t>{ 0u, 4161146400u, 1215812331u }));
}
