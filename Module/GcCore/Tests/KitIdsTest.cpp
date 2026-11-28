// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Tests kit path matching and settings-id normalization with names seen in live logs.

#include "Check.h"

#include <GcCore/KitIds.h>

using namespace Kyber::GcCore;

GC_TEST(KitShortNameIsTheLastPathSegment)
{
    GC_CHECK_EQ(KitShortName("Gameplay/Kits/Hero/Rey/Kit_Hero_Rey"), std::string("Kit_Hero_Rey"));
    GC_CHECK_EQ(KitShortName("Kit_Hero_Rey"), std::string("Kit_Hero_Rey"));
}

GC_TEST(KitPathsMatchIgnoringCaseShortNameOrSuffix)
{
    GC_CHECK(KitPathsMatch("Gameplay/Kits/Specials/RebelJumpTrooper/Kit_Special_RebelJumpTrooper",
                           "gameplay/kits/specials/rebeljumptrooper/kit_special_rebeljumptrooper"));
    GC_CHECK(KitPathsMatch("S9_1/Gameplay/Kits/A/Kit_A-AP", "Gameplay/Kits/Other/Kit_A-AP"));
    GC_CHECK(KitPathsMatch("Gameplay/Kits/Kit_Special_DeathTrooper", "DeathTrooper"));
    GC_CHECK(!KitPathsMatch("Gameplay/Kits/Kit_Hero_Rey", "Rey"));
    GC_CHECK(!KitPathsMatch("", "Rey"));
    GC_CHECK(!KitPathsMatch("Gameplay/Kits/Kit_Hero_Rey", "Gameplay/Kits/Kit_Hero_Leia"));
}

GC_TEST(NormalizedIdsMatchSettingsIdsToKitPaths)
{
    GC_CHECK_EQ(NormalizeKitId("Gameplay/Kits/Specials/RebelJumpTrooper/Kit_Special_RebelJumpTrooper"), std::string("REBELJUMPTROOPER"));
    GC_CHECK_EQ(NormalizeKitId("Kit_Hero_Rey"), std::string("REY"));
    GC_CHECK_EQ(StripFactionPrefix("REBELJUMPTROOPER"), std::string("JUMPTROOPER"));
    GC_CHECK_EQ(StripFactionPrefix("CISX"), std::string("CISX"));
    GC_CHECK(KitIdsMatch("REBEL_JUMPTROOPER", "Gameplay/Kits/Specials/RebelJumpTrooper/Kit_Special_RebelJumpTrooper"));
    GC_CHECK(KitIdsMatch("REY", "Gameplay/Kits/Hero/Rey/Kit_Hero_Rey"));
    GC_CHECK(KitIdsMatch("CLONE_JUMPTROOPER", "Kit_Special_RebelJumpTrooper"));
    GC_CHECK(!KitIdsMatch("AB", "AB"));
    GC_CHECK(!KitIdsMatch("ASSAULT", "Kit_Hero_Rey"));
    GC_CHECK_EQ(CompactKitTokens("Kit_Hero_Rey"), std::string("rey"));
}

GC_TEST(NoiseSettingIdsAreGameRules)
{
    GC_CHECK(IsNoiseSettingId("TIME_OF_DAY_FORCE_NIGHT"));
    GC_CHECK(IsNoiseSettingId("Blast"));
    GC_CHECK(!IsNoiseSettingId("REBEL_JUMPTROOPER"));
}
