/*
 * IncomeHold.h, part of OmniAI (sw_IN, October 26th 2026): the two rules that decide whether recruitment under the v2
 * engine keeps the build planner's saving for an income step. Header only, no game state, so tests/test_main.cpp checks
 * them directly.
 */
#pragma once

#include <utility>
#include <vector>

namespace omniai
{
/// A saving is worth holding when its whole path (gold equivalent) pays back from the gold a day it adds inside a third of
/// the valuation horizon. 72-tile map (56 days): a Capitol path from the Fort, about 29,000 for 2,000 a day, holds; 36-tile
/// map (28 days): the same path holds only from the Castle on.
inline bool incomePathRepaysFast(double pathCost, int gainPerDay, double horizonDays)
{
	return gainPerDay > 0 && pathCost > 0.0 && horizonDays > 0.0 && pathCost <= double(gainPerDay) * horizonDays / 3.0;
}

/// The gold recruitment keeps: the fast savings, in the order given, while their sum stays within what this week's income
/// can reach (gold in hand plus seven days of income). A saving that would pass that reach is skipped, not cut.
inline int incomeHoldWithin(const std::vector<std::pair<int, bool>> & savings, int gold, int dailyIncome)
{
	const long long reach = (long long)gold + 7LL * (long long)dailyIncome;
	long long total = 0;
	for(const auto & s : savings)
	{
		if(!s.second || s.first <= 0)
			continue;
		if(total + s.first > reach)
			continue;
		total += s.first;
	}
	return int(total);
}
}
