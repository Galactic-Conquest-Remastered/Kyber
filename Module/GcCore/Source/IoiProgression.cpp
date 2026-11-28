// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// IOI bot weapon table, trooper kit classification, and weapon tier decisions.

#include <GcCore/IoiProgression.h>

namespace Kyber::GcCore
{
namespace
{
// Complete table of IOI 6b70b0a2-7998-4ccd-b1e3-a14467025cda PlayerAbilityPickupEntityData identifiers.
constexpr IoiBotWeapon kIoiBotWeapons[] = {
    // Assault (Default Tier-0: 4169553482)
    { 4161146400u, 1, 1, 0, 4161146400u, 0u }, // A280
    { 1215812331u, 1, 2, 0, 1215812331u, 0u }, // CR-2
    { 524339041u,  1, 2, 3, 1215812331u, 0u }, // CR-2 w/ Ion Shot (U_BlasterRifle_CR2_Ion-AP)
    { 3350706083u, 1, 3, 0, 3350706083u, 0u }, // EL-16HFE
    { 1442458934u, 1, 4, 0, 1442458934u, 0u }, // E-11D

    // Heavy (Default Tier-0: 972882696)
    { 71245370u,   2, 1, 0, 71245370u,   0u }, // DC-15LE
    { 404037295u,  2, 1, 3, 71245370u,   0u }, // DC-15LE w/ Explosive Shot (U_HeavyBlaster_DC15_LE_Explode-AP)
    { 3779657404u, 2, 2, 0, 3779657404u, 0u }, // FWMB-10K
    { 824676517u,  2, 2, 3, 3779657404u, 0u }, // FWMB-10K w/ Auto Cooling + Ion Shot (U_HeavyBlaster_FWMB10Mod_Ion-AP)
    { 709597932u,  2, 3, 0, 709597932u,  0u }, // TL-50
    { 3653165616u, 2, 4, 0, 3653165616u, 0u }, // T-21
    { 622198364u,  2, 4, 3, 3653165616u, 0u }, // T-21 w/ Handling + Burst Mode (U_HeavyBlaster_T21Mod_Burst-AP)

    // Officer (Default Tier-0: 461815096 / 2130838477)
    { 660435573u,  3, 1, 0, 660435573u,  0u }, // S-5 AP unmodded (U_Pistol_S5-AP)
    { 2472282384u, 3, 1, 0, 2472282384u, 0u }, // S-5 stock
    { 178361574u,  3, 1, 3, 660435573u,  0u }, // S-5 w/ Ion Shot (U_Pistol_S5_Ion-AP)
    { 604572464u,  3, 2, 0, 604572464u,  0u }, // Blurrg-1120
    { 325640562u,  3, 2, 3, 604572464u,  0u }, // Blurrg-1120 w/ Improved Burst + Explosive Shot
    { 4117226880u, 3, 3, 0, 4117226880u, 0u }, // SE-44C
    { 819459060u,  3, 3, 3, 4117226880u, 0u }, // SE-44C w/ Rapid Fire (U_Pistol_SE44C_Rapid-AP)
    { 1078739429u, 3, 4, 0, 1078739429u, 0u }, // DL-18
    { 711909116u,  3, 4, 2, 1078739429u, 0u }, // DL-18 w/ Repeating Mode (U_Pistol_DL18Mod-AP)

    // Specialist (Default Tier-0: 3034045813 / 2361529108)
    { 670976673u,  4, 1, 2, 0u,          670976673u }, // IQA-11 w/ Bolt Speed (U_LongRange_IQA11-AP)
    { 170311263u,  4, 2, 2, 0u,          170311263u }, // A280-CFE w/ Dual Zoom + Burst Mode (U_LongRange_A280CFE_Burst-AP)
    { 990415960u,  4, 2, 3, 0u,          170311263u }, // A280-CFE w/ Ion Shot (U_LongRange_A280CFE_Ion-AP)
    { 993929699u,  4, 3, 2, 0u,          993929699u }, // NT-242 w/ Dual Zoom + Cooling (U_LongRange_NT242-AP)
    { 421348521u,  4, 3, 3, 0u,          993929699u }, // NT-242 w/ Disruptor Shot (U_LongRange_NT242_Ion-AP)
    { 548614992u,  4, 4, 2, 0u,          548614992u }, // Cycler Rifle w/ Dual Zoom + Recoil (U_LongRange_CyclerRifleMod-Ion)
};

// True when lowerName contains word.
bool Has(const std::string& lowerName, const char* word)
{
    return lowerName.find(word) != std::string::npos;
}
} // namespace

std::span<const IoiBotWeapon> IoiBotWeapons()
{
    return kIoiBotWeapons;
}

const IoiBotWeapon* FindIoiBotWeapon(uint32_t abilityId)
{
    for (const IoiBotWeapon& entry : kIoiBotWeapons)
    {
        if (entry.abilityId == abilityId)
        {
            return &entry;
        }
    }
    return nullptr;
}

IoiTrooperKitClass ClassifyIoiTrooperKit(uint32_t gameplayId, const std::string& lowerName)
{
    switch (gameplayId)
    {
    case 2299092488u: // GP_Assault_AP-Vanguard
        return { 1, 0 };
    case 3599513324u: // GP_Assault_AP-AcidLauncher
        return { 1, 2 };
    case 4285951226u: // GP_Heavy_AP-Mobile
        return { 2, 0 };
    case 2944212498u: // GP_Heavy_AP (Barrage + Supercharged Sentry)
        return { 2, 2 };
    case 1408762610u: // GP_Heavy_AP-AntiVehicle (Ion Turret + Explosive Sentry)
        return { 2, 3 };
    case 777255945u: // GP_Officer_AP-Shield
        return { 3, 0 };
    case 2823303862u: // GP_Officer_AP-Disrupt (Disruption + Blast Command)
        return { 3, 2 };
    case 1157766000u: // GP_Officer_AP-Defuser (Defuser + Recharge Command)
        return { 3, 3 };
    case 2662634462u: // GP_Specialist_AP
        return { 4, 0 };
    default:
        break;
    }

    if (Has(lowerName, "assault"))
    {
        return { 1, Has(lowerName, "acid") ? 2 : 0 };
    }
    if (Has(lowerName, "heavy"))
    {
        return { 2, Has(lowerName, "antivehicle") ? 3 : 0 };
    }
    if (Has(lowerName, "officer"))
    {
        return { 3, Has(lowerName, "defuser") ? 3 : (Has(lowerName, "disrupt") ? 2 : 0) };
    }
    if (Has(lowerName, "specialist"))
    {
        return { 4, 0 };
    }
    return {};
}

IoiWeaponChoice ChooseIoiBotWeapon(uint32_t abilityId, int maxGunTier, int maxAttTier)
{
    IoiWeaponChoice choice;
    choice.abilityId = abilityId;
    if (maxGunTier < 0 && maxAttTier < 0)
    {
        return choice;
    }
    const IoiBotWeapon* entry = FindIoiBotWeapon(abilityId);
    if (entry == nullptr)
    {
        return choice;
    }

    const int effGunTier = maxGunTier < 0 ? kIoiMaxGunTier : maxGunTier;
    const int effAttTier = maxAttTier < 0 ? kIoiMaxAttachmentTier : maxAttTier;

    if (entry->gunTier <= effGunTier)
    {
        if (entry->attTier <= effAttTier)
        {
            return choice;
        }
        if (effAttTier >= 2 && entry->tier2AttAbilityId != 0)
        {
            choice.kind = IoiWeaponChoice::Kind::Replace;
            choice.abilityId = entry->tier2AttAbilityId;
            return choice;
        }
        if (entry->unmoddedAbilityId != 0)
        {
            choice.kind = IoiWeaponChoice::Kind::Replace;
            choice.abilityId = entry->unmoddedAbilityId;
            return choice;
        }
        choice.kind = IoiWeaponChoice::Kind::Block;
        choice.abilityId = 0;
        return choice;
    }

    if (effGunTier <= 0)
    {
        choice.kind = IoiWeaponChoice::Kind::Block;
        choice.abilityId = 0;
        return choice;
    }

    choice.kind = IoiWeaponChoice::Kind::PickCandidate;
    choice.abilityId = 0;
    choice.candidates.push_back(0u);
    for (const IoiBotWeapon& cand : kIoiBotWeapons)
    {
        if (cand.trooperClass == entry->trooperClass && cand.gunTier <= effGunTier && cand.attTier <= effAttTier &&
            choice.candidates.size() < kIoiMaxWeaponCandidates)
        {
            choice.candidates.push_back(cand.abilityId);
        }
    }
    return choice;
}
} // namespace Kyber::GcCore
