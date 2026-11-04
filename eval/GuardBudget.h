/*
 * GuardBudget.h, part of OmniAI (sw_HD, October 26th 2026): when the guard of an income object is fought although the loss
 * budget refuses it. Header only, no game state, so tests/test_main.cpp checks it directly.
 */
#pragma once

namespace omniai
{
/// Gold a day at the build planner's prices: gold 1, wood and ore 100, the rare four 200 (OmniAI.cpp goldEquivalent).
inline double dailyGoldEquivalent(bool gold, bool woodOrOre, int quantity)
{
	return double(quantity) * (gold ? 1.0 : woodOrOre ? 100.0 : 200.0);
}

/// sw_HD: fight a guard the loss budget refused when it guards an income object of at least 1,000 gold a day, the estimate wins
/// and keeps at least 0.55 (PREREG-EC stage A: estimates of 0.55-0.65 kept 0.81-0.83 in play, 0.50-0.55 kept 0.58), the object's
/// value is at least twice the expected loss, and nobody seen can punish the hero afterwards.
inline bool incomeGuardFight(bool win, double kept, double dailyGold, double reward, double army, bool safeAfter)
{
	if(!win || kept < 0.55 || kept > 1.0 || dailyGold < 1000.0 || army <= 0.0 || !safeAfter)
		return false;
	return reward >= 2.0 * (1.0 - kept) * army;
}
}
