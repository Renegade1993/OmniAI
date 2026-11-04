/*
 * LevelReach.h, part of OmniAI (sw_XL, October 26th 2026): the distance from a foe to a tile on the other map level, through the
 * level passages OmniAI knows both ends of. Header only and generic in the point type, so tests/test_main.cpp checks it on int3.
 */
#pragma once

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <utility>
#include <vector>

namespace omniai
{
template<class P>
int levelChebyshev(const P & a, const P & b)
{
	return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
}

/// The shortest Chebyshev route from `from` to `to` on another level through one passage (entrance on from's level, exit on
/// to's level); INT_MAX when no known passage connects the two levels. Same-level points are measured directly.
template<class P>
int viaPassages(const P & from, const P & to, const std::vector<std::pair<P, P>> & passages)
{
	if(from.z == to.z)
		return levelChebyshev(from, to);
	int best = INT_MAX;
	for(const auto & p : passages)
		if(p.first.z == from.z && p.second.z == to.z)
			best = std::min(best, levelChebyshev(from, p.first) + levelChebyshev(p.second, to));
	return best;
}
}
