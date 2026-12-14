// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Tests the GCR1, GCS1, and GCU1 line parsers against the formats the gc-conquest plugin sends.

#include "Check.h"

#include <GcCore/Wire.h>

using namespace Kyber::GcCore;

GC_TEST(ReinforcementLineParsesCountsAndLockMarksInOrder)
{
    const auto line = ParseReinforcementLine("GCR1|Kits/Death:2:5|Kits/ATST:0:0|Kits/ATST:L|S9_1/Gameplay/Kits/A-AP:0:3");
    GC_CHECK(line.has_value());
    GC_CHECK_EQ(line->counts.size(), size_t{ 3 });
    GC_CHECK_EQ(line->counts[0].kit, std::string("Kits/Death"));
    GC_CHECK_EQ(line->counts[0].cur, 2);
    GC_CHECK_EQ(line->counts[0].start, 5);
    GC_CHECK_EQ(line->counts[2].kit, std::string("S9_1/Gameplay/Kits/A-AP"));
    GC_CHECK_EQ(line->lockMarks.size(), size_t{ 1 });
    GC_CHECK_EQ(line->lockMarks[0].kit, std::string("Kits/ATST"));
}

GC_TEST(ReinforcementLineKeepsColonsInKitNames)
{
    const auto line = ParseReinforcementLine("GCR1|Mod:Kits/X:1:2");
    GC_CHECK_EQ(line->counts.size(), size_t{ 1 });
    GC_CHECK_EQ(line->counts[0].kit, std::string("Mod:Kits/X"));
}

GC_TEST(ReinforcementLineSkipsMalformedEntries)
{
    const auto line = ParseReinforcementLine("GCR1||:1:2|Kit:-1:2|Kit:1:x|Kit:1234567890:1|Kit:X|a:b:L|Kit::3|Good:0:1|");
    GC_CHECK_EQ(line->counts.size(), size_t{ 1 });
    GC_CHECK_EQ(line->counts[0].kit, std::string("Good"));
    GC_CHECK_EQ(line->lockMarks.size(), size_t{ 0 });
}

GC_TEST(ReinforcementLineParsesBotCountsAfterTheirKits)
{
    const auto line = ParseReinforcementLine("GCR1|Kits/Death:2:5|Kits/Death:B3|Mod:Kits/X:B12|Kits/Y:B|Kits/Z:Bx|:B1|Kits/W:B-1");
    GC_CHECK_EQ(line->counts.size(), size_t{ 1 });
    GC_CHECK_EQ(line->botCounts.size(), size_t{ 2 });
    GC_CHECK_EQ(line->botCounts[0].kit, std::string("Kits/Death"));
    GC_CHECK_EQ(line->botCounts[0].bots, 3);
    GC_CHECK_EQ(line->botCounts[1].kit, std::string("Mod:Kits/X"));
    GC_CHECK_EQ(line->botCounts[1].bots, 12);
    GC_CHECK_EQ(line->lockMarks.size(), size_t{ 0 });
}

GC_TEST(ReinforcementLineRejectsOtherPrefixesAndLongLines)
{
    GC_CHECK(!ParseReinforcementLine("GCS1|1:2").has_value());
    GC_CHECK(!ParseReinforcementLine("GCR1").has_value());
    GC_CHECK(ParseReinforcementLine("GCR1|").has_value());
    GC_CHECK(ParseReinforcementLine(std::string("GCR1|") + std::string(507, 'k')).has_value());
    GC_CHECK(!ParseReinforcementLine(std::string("GCR1|") + std::string(508, 'k')).has_value());
}

GC_TEST(StarLineParsesTwoLevels)
{
    StarLevels levels;
    GC_CHECK(ParseStarLine("GCS1|2:-1", levels) == LineStatus::Ok);
    GC_CHECK_EQ(levels.team1, 2);
    GC_CHECK_EQ(levels.team2, -1);
    GC_CHECK(ParseStarLine("GCS1|2", levels) == LineStatus::Malformed);
    GC_CHECK(ParseStarLine("GCR1|2:1", levels) == LineStatus::NotThisFormat);
}

GC_TEST(StarLevelsClampToMinusOneThroughThree)
{
    GC_CHECK_EQ(ClampStarLevel(-7), -1);
    GC_CHECK_EQ(ClampStarLevel(0), 0);
    GC_CHECK_EQ(ClampStarLevel(3), 3);
    GC_CHECK_EQ(ClampStarLevel(9), 3);
}

GC_TEST(UnlockLineParsesSetAndAppend)
{
    UnlockLine line;
    GC_CHECK(ParseUnlockLine("GCU1|S|7|10,20, 30", line) == LineStatus::Ok);
    GC_CHECK(line.replace);
    GC_CHECK_EQ(line.generation, uint32_t{ 7 });
    GC_CHECK(line.bits == (std::vector<uint32_t>{ 10, 20, 30 }));
    GC_CHECK(ParseUnlockLine("GCU1|A|7|40", line) == LineStatus::Ok);
    GC_CHECK(!line.replace);
    GC_CHECK(line.bits == (std::vector<uint32_t>{ 40 }));
    GC_CHECK(ParseUnlockLine("GCU1|S|3|", line) == LineStatus::Ok);
    GC_CHECK(line.bits.empty());
    GC_CHECK_EQ(line.team, 0);
}

GC_TEST(UnlockLineParsesTeamTag)
{
    UnlockLine line;
    GC_CHECK(ParseUnlockLine("GCU1|S1|4|528,529", line) == LineStatus::Ok);
    GC_CHECK(line.replace);
    GC_CHECK_EQ(line.team, 1);
    GC_CHECK_EQ(line.generation, uint32_t{ 4 });
    GC_CHECK(line.bits == (std::vector<uint32_t>{ 528, 529 }));
    GC_CHECK(ParseUnlockLine("GCU1|A2|5|600", line) == LineStatus::Ok);
    GC_CHECK(!line.replace);
    GC_CHECK_EQ(line.team, 2);
    GC_CHECK(line.bits == (std::vector<uint32_t>{ 600 }));
}

GC_TEST(UnlockLineReportsBadOpAndGeneration)
{
    UnlockLine line;
    GC_CHECK(ParseUnlockLine("GCU1|X|1|2", line) == LineStatus::BadOp);
    GC_CHECK(ParseUnlockLine("GCU1|S3|1|2", line) == LineStatus::BadOp);
    GC_CHECK(ParseUnlockLine("GCU1|S12|1|2", line) == LineStatus::BadOp);
    GC_CHECK(ParseUnlockLine("GCU1|S1|2", line) == LineStatus::BadGeneration);
    GC_CHECK(ParseUnlockLine("GCU1|S||2", line) == LineStatus::BadGeneration);
    GC_CHECK(ParseUnlockLine("GCU1|", line) == LineStatus::BadOp);
    GC_CHECK(ParseUnlockLine("GCU1|S|x|2", line) == LineStatus::BadGeneration);
    GC_CHECK(ParseUnlockLine("GCS1|1:2", line) == LineStatus::NotThisFormat);
}

GC_TEST(UnlockBitsStopAtTheFirstNonDigit)
{
    GC_CHECK(ParseUnlockBits("1,2,x,3") == (std::vector<uint32_t>{ 1, 2 }));
    GC_CHECK(ParseUnlockBits(",, 5") == (std::vector<uint32_t>{ 5 }));
    GC_CHECK(ParseUnlockBits(nullptr).empty());
}
