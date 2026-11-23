/*
 * engine/Engine.cpp, part of the OmniAI VCMI plugin
 *
 * License: GNU General Public License v2.0 or later
 *
 * The v2 execution engine. See Engine.h for the shape of a day.
 */
#include "../StdInc.h"
#include "Engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <regex>
#include <sstream>

#include "callback/CCallback.h"
#include "mapObjects/CGHeroInstance.h"
#include "mapObjects/CGObjectInstance.h"
#include "mapObjects/CGTownInstance.h"
#include "mapObjects/CGDwelling.h"
#include "mapObjects/CGResource.h"
#include "mapObjects/CGCreature.h"
#include "mapObjects/MiscObjects.h"
#include "../eval/GuardBudget.h"
#include "../eval/LevelReach.h"
#include "mapping/TerrainTile.h"
#include "pathfinder/CGPathNode.h"
#include "rewardable/Interface.h"
#include "rewardable/Configuration.h"
#include "rewardable/Reward.h"

namespace omniai::v2
{

namespace
{
int chebyshev(const int3 & a, const int3 & b)
{
	return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
}

std::string fmt0(double v)
{
	std::ostringstream o;
	o << std::fixed << std::setprecision(0) << v;
	return o.str();
}

std::string fmt2(double v)
{
	std::ostringstream o;
	o << std::fixed << std::setprecision(2) << v;
	return o.str();
}

// sw_BS (v2-exp-BS df494fc): what a carrier's stacks add to the main hero's
// best seven creature types (Nullkiller 1's reinforcement rule).
double reinforcement(const CCreatureSet & to, std::initializer_list<const CCreatureSet *> from)
{
	std::map<CreatureID, double> byType;
	auto add = [&byType](const CCreatureSet & set)
	{
		for(const auto & slot : set.Slots())
			if(slot.second && slot.second->getCreature())
				byType[slot.second->getCreature()->getId()] += double(slot.second->getPower());
	};
	add(to);
	for(const CCreatureSet * set : from)
		if(set)
			add(*set);
	std::vector<double> values;
	for(const auto & kv : byType)
		values.push_back(kv.second);
	std::sort(values.rbegin(), values.rend());
	double best = 0.0;
	for(size_t i = 0; i < values.size() && i < size_t(GameConstants::ARMY_SIZE); ++i)
		best += values[i];
	return std::max(0.0, best - double(to.getArmyStrength()));
}
}

Engine::Engine(IEngineHost & host, Settings settings)
	: host_(host), s_(settings)
{
}

Settings loadSettings(const std::string & path, std::string & hash, std::string & note)
{
	Settings s;
	// Every field, in a fixed order; a new field goes at the end of its list.
	const std::vector<std::pair<const char *, double *>> reals = {
		{"lossBudget", &s.lossBudget}, {"momentum", &s.momentum}, {"horizonDays", &s.horizonDays},
		{"gatherWorth", &s.gatherWorth}, {"garrisonWorth", &s.garrisonWorth}, {"courierWorth", &s.courierWorth},
		{"heroKillBonus", &s.heroKillBonus}, {"enemyArmyWorth", &s.enemyArmyWorth}, {"xpScaleMain", &s.xpScaleMain},
		{"xpScaleSupport", &s.xpScaleSupport}, {"needCap", &s.needCap}, {"goldNeedCap", &s.goldNeedCap},
		{"valueExponent", &s.valueExponent}, {"onwardShare", &s.onwardShare}, {"townSwitchMargin", &s.townSwitchMargin},
		{"lossWeight", &s.lossWeight}, {"densityPrior", &s.densityPrior}, {"densityPriorTiles", &s.densityPriorTiles}};
	const std::vector<std::pair<const char *, int *>> ints = {
		{"onwardRadius", &s.onwardRadius}, {"maxPasses", &s.maxPasses}, {"baseHeroes", &s.baseHeroes},
		{"maxHeroes", &s.maxHeroes}};
	// S465 (K 2026-11-22: "It should ship with whatever the best switch configuration is"): the best known
	// configuration is the built-in default, the six switches of the benchmark arm BS (SP, CG, OB, NR, DW, DL).
	// A parameter file still turns any of them off with "sw_<name>": 0; with no file OmniAI plays BS.
	for(const char * name : {"SP", "CG", "OB", "NR", "DW", "DL"})
		s.switches[name] = 1;
	std::string set, unknown, text;
	bool haveFile = false;
	if(!path.empty())
	{
		std::ifstream in(path, std::ios::binary);
		if(in)
		{
			std::ostringstream ss;
			ss << in.rdbuf();
			text = ss.str();
			haveFile = true;
		}
	}
	if(haveFile)
	{
		static const std::regex kv("\"([A-Za-z_][A-Za-z0-9_]*)\"\\s*:\\s*(-?[0-9.]+(?:[eE][-+]?[0-9]+)?|true|false)");
		for(std::sregex_iterator it(text.begin(), text.end(), kv), end; it != end; ++it)
		{
			const std::string key = (*it)[1];
			const std::string raw = (*it)[2];
			const double v = raw == "true" ? 1.0 : raw == "false" ? 0.0 : std::atof(raw.c_str());
			bool known = false;
			if(key.rfind("sw_", 0) == 0)
			{
				s.switches[key.substr(3)] = v != 0.0 ? 1 : 0;
				known = true;
			}
			for(auto & f : reals)
				if(key == f.first)
				{
					if(*f.second != v)
						set += std::string(set.empty() ? "" : ",") + key + "=" + raw;
					*f.second = v;
					known = true;
				}
			for(auto & f : ints)
				if(key == f.first)
				{
					if(*f.second != int(v))
						set += std::string(set.empty() ? "" : ",") + key + "=" + raw;
					*f.second = int(v);
					known = true;
				}
			if(!known)
				unknown += std::string(unknown.empty() ? "" : ",") + key;
		}
	}
	// The hash covers what the engine will play with, not how the file spells it.
	std::string canon, sw;
	char buf[64];
	for(auto & f : reals)
	{
		std::snprintf(buf, sizeof(buf), "%s=%.9g;", f.first, *f.second);
		canon += buf;
	}
	for(auto & f : ints)
	{
		std::snprintf(buf, sizeof(buf), "%s=%d;", f.first, *f.second);
		canon += buf;
	}
	for(const auto & e : s.switches)
		if(e.second)
		{
			canon += "sw_" + e.first + "=1;";
			sw += std::string(sw.empty() ? "" : ",") + e.first;
		}
	uint64_t h = 1469598103934665603ULL;
	for(unsigned char c : canon)
	{
		h ^= c;
		h *= 1099511628211ULL;
	}
	std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
	hash = buf;
	note = "file=" + (haveFile ? path : std::string("none")) + " set=" + (set.empty() ? "-" : set)
		+ " sw=" + (sw.empty() ? "-" : sw) + " unknown=" + (unknown.empty() ? "-" : unknown);
	return s;
}

bool Engine::carriesForMain(const CGHeroInstance * hero, const CPathsInfo * paths) const
{
	if(!hero || !paths || mainHero_ < 0 || hero->id.getNum() == mainHero_)
		return false;
	const CGHeroInstance * main = host_.game().getHero(ObjectInstanceID(mainHero_));
	if(!main)
		return false;
	if(armyOf(hero) < std::max(1500.0, 0.25 * armyOf(main)))
		return false;
	const auto failed = gatherFailed_.find(hero->id.getNum());
	if(failed != gatherFailed_.end() && day_ - failed->second < 3)
		return false;
	const CGPathNode * node = paths->getPathInfo(main->visitablePos());
	return node && node->reachable() && double(node->turns) <= s_.horizonDays;
}

double Engine::armyOf(const CGHeroInstance * hero)
{
	return hero ? double(hero->getArmyStrength()) : 0.0;
}

std::string Engine::kindName(Target::Kind kind)
{
	switch(kind)
	{
		case Target::Kind::Visit: return "visit";
		case Target::Kind::Monster: return "fight";
		case Target::Kind::OwnTown: return "town";
		case Target::Kind::Gather: return "gather";
		case Target::Kind::Explore: return "explore";
		case Target::Kind::EnemyHero: return "hunt";
		case Target::Kind::EnemyTown: return "capture";
	}
	return "?";
}

// sw_OB: one hero move's reasons as one JSON line (the observer contract): the option taken and up to three this hero did not
// take this pass, best first.
std::string Engine::reasonsJson(const Option & o, const std::vector<Target> & targets, const CGHeroInstance * hero, int pass) const
{
	auto esc = [](const std::string & s)
	{
		std::string r;
		for(char c : s)
		{
			if(c == '"' || c == '\\')
				r += '\\';
			if(static_cast<unsigned char>(c) >= 0x20)
				r += c;
		}
		return r;
	};
	auto tile = [](const int3 & p) { return "[" + std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.z) + "]"; };
	const Target & t = targets[o.target];
	std::string j = "{\"day\":" + std::to_string(day_) + ",\"pass\":" + std::to_string(pass)
		+ ",\"hero\":\"" + esc(hero->getNameTranslated()) + "\",\"main\":" + (o.hero == mainHero_ ? "true" : "false")
		+ ",\"from\":" + tile(hero->visitablePos()) + ",\"to\":" + tile(t.tile)
		+ ",\"kind\":\"" + kindName(t.kind) + "\",\"target\":\"" + esc(t.name) + "\",\"reward\":" + fmt0(o.reward)
		+ ",\"loss\":" + fmt0(o.loss) + ",\"days\":" + fmt2(o.days) + ",\"score\":" + fmt0(o.score) + ",\"alts\":[";
	std::vector<const Option *> alts;
	for(const Option & a : passOptions_)
		if(a.hero == o.hero && a.target != o.target)
			alts.push_back(&a);
	std::sort(alts.begin(), alts.end(), [](const Option * a, const Option * b) { return a->score > b->score; });
	for(size_t i = 0; i < alts.size() && i < 3; ++i)
	{
		const Target & at = targets[alts[i]->target];
		j += std::string(i ? "," : "") + "{\"kind\":\"" + kindName(at.kind) + "\",\"target\":\"" + esc(at.name)
			+ "\",\"to\":" + tile(at.tile) + ",\"score\":" + fmt0(alts[i]->score) + "}";
	}
	return j + "]}";
}

void Engine::makeTurn()
{
	CCallback & cb = host_.game();
	day_ = cb.getDate(Date::DAY);
	blocked_.clear();
	stopGuards_.clear();
	doneToday_.clear();
	noMoves_.clear();
	movesToday_ = 0;
	xpIdle_ = 0;
	xpSafe_ = 0;
	xpSteps_ = 0;
	xpGuard_ = s_.on("XP") && !host_.threatenedTowns().empty();

	hireToCap();
	host_.townPhase(true);

	int passes = 0;
	for(int pass = 1; pass <= s_.maxPasses; ++pass)
	{
		passes = pass;
		if(pass > 1)
			host_.townPhase(false);
		pickMainHero();
		// A hero in a garrison slot has no paths, so no job ever reaches it:
		// the town code seats the doorway hero there to free the door for a
		// hire, and nothing stepped it out again (V2M1W2 map 10: the main
		// hero, 55444, sat in Ayer from day 26, while a support hero walked at
		// the occupied door every pass). Out it comes, unless its town is
		// under threat.
		{
			const std::vector<TownThreat> threats = host_.threatenedTowns();
			for(const CGTownInstance * town : cb.getTownsInfo())
			{
				if(!town || !town->getGarrisonHero() || town->getVisitingHero())
					continue;
				bool threatened = false;
				for(const TownThreat & th : threats)
					if(th.townId == town->id.getNum())
						threatened = true;
				if(threatened)
					continue;
				const CGHeroInstance * h = town->getGarrisonHero();
				if(pass == 1)
					host_.logLine("   V2 UNGARRISON " + h->getNameTranslated() + " steps out of " + town->getNameTranslated());
				host_.leaveGarrison(town);
			}
		}
		const std::vector<Target> targets = proposeTargets();
		std::vector<Option> scored = scoreOptions(targets);
		if(s_.on("OB"))
			passOptions_ = scored;
		const std::vector<Option> plan = assign(std::move(scored), targets);
		// sw_XP: a main hero left with its day's movement and no job steps up
		// once to the 5% pickup floor, then once to the 0.50 loss budget for
		// neutral stacks (FINISH-BI: 8 such days a game, 90th percentile 25),
		// unless a town of ours is threatened today.
		if(s_.on("XP") && !xpGuard_ && xpIdle_ < 2 && mainIdleIn(plan))
		{
			++xpIdle_;
			if(plan.empty())
				continue;
		}
		if(plan.empty())
			break;
		// A pass in which every assigned walk failed still made progress:
		// those jobs are now blocked for the day and the next pass gives the
		// heroes their next-best ones. The day ends only when a pass neither
		// moved anyone nor ruled anything out (V2M1J map 01: heroes ended
		// days with all their movement because one failed walk ended the
		// loop).
		const size_t blockedBefore = blocked_.size();
		if(!execute(plan, targets, pass) && blocked_.size() == blockedBefore)
			break;
	}

	int heroes = 0, idle = 0;
	double mpLeft = 0.0, mpAll = 0.0;
	std::ostringstream left;
	for(const CGHeroInstance * h : cb.getHeroesInfo())
	{
		if(!h)
			continue;
		++heroes;
		const double lim = double(std::max(1, h->movementPointsLimit(true)));
		mpLeft += std::min(lim, double(h->movementPointsRemaining()));
		mpAll += lim;
		if(h->movementPointsRemaining() >= h->movementPointsLimit(true))
			++idle;
		if(h->movementPointsRemaining() > 0.25 * lim)
			left << " " << h->getNameTranslated() << ":" << fmt0(100.0 * h->movementPointsRemaining() / lim) << "%";
	}
	// Movement left unspent at the end of the day, the share of every hero's
	// allowance, and which heroes stopped with more than a quarter left.
	host_.logLine("   V2 d" + std::to_string(day_) + " passes=" + std::to_string(passes)
		+ " moves=" + std::to_string(movesToday_) + " heroes=" + std::to_string(heroes)
		+ " unmoved=" + std::to_string(idle) + " mpLeft=" + fmt0(100.0 * mpLeft / std::max(1.0, mpAll)) + "%"
		+ " main=" + std::to_string(mainHero_) + " dens=" + fmt0(density_)
		+ (left.str().empty() ? "" : " |" + left.str()));
	if(s_.on("XP"))
	{
		const CGHeroInstance * main = mainHero_ >= 0 ? cb.getHero(ObjectInstanceID(mainHero_)) : nullptr;
		host_.logLine("   V2 XP d" + std::to_string(day_) + ": " + (main ? main->getNameTranslated() : std::string("-"))
			+ " idle=" + std::to_string(xpIdle_) + " safe=" + std::to_string(xpSafe_)
			+ " steps=" + std::to_string(xpSteps_)
			+ " guard=" + (xpGuard_ ? "on" : "off"));
	}
}

bool Engine::mainIdleIn(const std::vector<Option> & plan) const
{
	if(mainHero_ < 0 || doneToday_.count(mainHero_))
		return false;
	const CGHeroInstance * main = host_.game().getHero(ObjectInstanceID(mainHero_));
	if(!main || double(main->movementPointsRemaining()) < 0.75 * double(std::max(1, main->movementPointsLimit(true))))
		return false;
	for(const Option & o : plan)
		if(o.hero == mainHero_)
			return false;
	return true;
}

bool Engine::xpFoeNearer(const int3 & tile, const CGHeroInstance * hero) const
{
	if(!hero)
		return true;
	const int ours = chebyshev(hero->visitablePos(), tile);
	for(const FoeInfo & f : xpFoes_)
		if(f.ageDays <= 3 && f.pos.z == tile.z && chebyshev(f.pos, tile) < ours)
			return true;
	return false;
}

bool Engine::xpStepSafe(const int3 & tile, double after) const
{
	for(const FoeInfo & f : xpFoes_)
		if(f.ageDays <= 3 && f.pos.z == tile.z && f.strength >= after
			&& chebyshev(f.pos, tile) <= f.reach * (1 + f.ageDays))
			return false;
	return true;
}

double heroWorth(const CGHeroInstance * hero)
{
	if(!hero)
		return 0.0;
	double v = double(hero->level) + hero->getBasePrimarySkillValue(PrimarySkill::ATTACK)
		+ hero->getBasePrimarySkillValue(PrimarySkill::DEFENSE);
	for(const SecondarySkill s : {SecondarySkill(SecondarySkill::OFFENCE), SecondarySkill(SecondarySkill::ARMORER),
		SecondarySkill(SecondarySkill::ARCHERY), SecondarySkill(SecondarySkill::TACTICS),
		SecondarySkill(SecondarySkill::LEADERSHIP), SecondarySkill(SecondarySkill::LOGISTICS)})
		v += 2.0 * hero->getSecSkillLevel(s);
	return v;
}

int Engine::chooseSecondarySkill(const CGHeroInstance * hero, const std::vector<SecondarySkill> & offered) const
{
	// The legacy choice was random among known skills, so a main hero could
	// end up with Eagle Eye and Navigation while Nullkiller's took Logistics
	// and Offence. The fighting hero values movement and the skills that
	// multiply every stack; the others value movement and income.
	if(offered.empty())
		return 0;
	const bool fighter = hero && hero->id.getNum() == mainHero_;
	auto score = [&](SecondarySkill s) -> double
	{
		double v = 0.0;
		switch(s.toEnum())
		{
			case SecondarySkill::LOGISTICS: v = 10; break;
			case SecondarySkill::OFFENCE: v = fighter ? 9 : 1; break;
			case SecondarySkill::ARMORER: v = fighter ? 9 : 1; break;
			case SecondarySkill::EARTH_MAGIC: v = fighter ? 8 : 2; break;
			case SecondarySkill::NECROMANCY: v = 8; break;
			case SecondarySkill::AIR_MAGIC: v = fighter ? 6 : 2; break;
			case SecondarySkill::TACTICS: v = fighter ? 6 : 0; break;
			case SecondarySkill::ARCHERY: v = fighter ? 6 : 0; break;
			case SecondarySkill::WISDOM: v = fighter ? 6 : 2; break;
			case SecondarySkill::PATHFINDING: v = fighter ? 5 : 8; break;
			case SecondarySkill::LEADERSHIP: v = fighter ? 5 : 1; break;
			case SecondarySkill::RESISTANCE: v = fighter ? 5 : 0; break;
			case SecondarySkill::INTELLIGENCE: v = fighter ? 4 : 1; break;
			case SecondarySkill::DIPLOMACY: v = 4; break;
			case SecondarySkill::WATER_MAGIC: v = fighter ? 4 : 1; break;
			case SecondarySkill::FIRE_MAGIC: v = fighter ? 4 : 1; break;
			case SecondarySkill::LUCK: v = fighter ? 4 : 1; break;
			case SecondarySkill::SORCERY: v = fighter ? 3 : 0; break;
			case SecondarySkill::SCOUTING: v = fighter ? 2 : 6; break;
			case SecondarySkill::ESTATES: v = fighter ? 2 : 6; break;
			case SecondarySkill::BALLISTICS: v = fighter ? 2 : 0; break;
			case SecondarySkill::ARTILLERY: v = fighter ? 2 : 0; break;
			case SecondarySkill::LEARNING: v = 2; break;
			case SecondarySkill::MYSTICISM: v = 1; break;
			case SecondarySkill::SCHOLAR: v = 1; break;
			case SecondarySkill::FIRST_AID: v = 1; break;
			case SecondarySkill::NAVIGATION: v = 0; break;
			case SecondarySkill::EAGLE_EYE: v = 0; break;
			default: v = 1; break;
		}
		// Deepening a skill the hero already has is worth a little more.
		if(hero && hero->getSecSkillLevel(s) > 0)
			v += 2;
		return v;
	};
	int best = 0;
	for(int i = 1; i < int(offered.size()); ++i)
		if(score(offered[i]) > score(offered[best]))
			best = i;
	return best;
}

void Engine::hireToCap()
{
	CCallback & cb = host_.game();
	int towns = 0;
	for(const CGTownInstance * t : cb.getTownsInfo())
		if(t)
			++towns;
	const int cap = std::min(s_.maxHeroes, s_.baseHeroes + std::max(0, towns - 1));
	for(int i = 0; i < 3 && int(cb.getHeroesInfo().size()) < cap; ++i)
		if(!host_.hireOne())
			break;
}

void Engine::pickMainHero()
{
	CCallback & cb = host_.game();
	const CGHeroInstance * current = mainHero_ >= 0 ? cb.getHero(ObjectInstanceID(mainHero_)) : nullptr;
	const CGHeroInstance * best = nullptr;
	if(s_.on("MH"))
	{
		// sw_MH: the role goes by the hero, not by the troops it holds
		// (Nullkiller's HeroManager): a fresh hire standing in town takes the
		// week's recruits and, ranked by army, took the role in 107 of BI's 144
		// free changes on BIN's slots. Army breaks ties within 5% only.
		// Pass 97: a challenger needs a quarter of the largest hero army, and a
		// garrison slot rules out challengers only, never the incumbent.
		double maxArmy = 0.0;
		for(const CGHeroInstance * h : cb.getHeroesInfo())
			if(h)
				maxArmy = std::max(maxArmy, armyOf(h));
		auto eligible = [&](const CGHeroInstance * h)
		{
			return h && (h == current || (!h->isGarrisoned() && armyOf(h) >= 0.25 * maxArmy));
		};
		double top = -1.0;
		for(const CGHeroInstance * h : cb.getHeroesInfo())
			if(eligible(h))
				top = std::max(top, heroWorth(h));
		for(const CGHeroInstance * h : cb.getHeroesInfo())
			if(eligible(h) && heroWorth(h) >= 0.95 * top && (!best || armyOf(h) > armyOf(best)))
				best = h;
		if(current && best && best != current && heroWorth(best) < 1.3 * heroWorth(current))
			best = current;
		if(!best)
			best = current;
	}
	else if(s_.on("CL"))
	{
		// sw_CL (v2-exp-CL 13b0fc2, CL2): the army moves between heroes, a
		// hero's levels and primary skills do not. A hero is scored by its
		// own fighting strength times the army that can pool on it: its own
		// and every other hero's that reaches it inside the gather horizon.
		// On BIN, 64% of main-role switches went to a level-1 hero.
		const auto heroes = cb.getHeroesInfo();
		std::map<int32_t, std::shared_ptr<const CPathsInfo>> pathsOf;
		for(const CGHeroInstance * o : heroes)
			if(o)
				pathsOf[o->id.getNum()] = host_.paths(o);
		auto value = [&](const CGHeroInstance * h) -> double
		{
			double pool = armyOf(h);
			for(const CGHeroInstance * o : heroes)
			{
				if(!o || o == h)
					continue;
				const auto & po = pathsOf[o->id.getNum()];
				const CGPathNode * n = po ? po->getPathInfo(h->visitablePos()) : nullptr;
				if(n && n->reachable() && double(n->turns) <= s_.horizonDays)
					pool += armyOf(o);
			}
			// Fighting strength only (October 15th, the Opus Reviewer's pass 93):
			// getHeroStrength's magic term uses mana left over its limit, so a
			// main hero that had cast its spells lost the role to a fresh hire.
			return h->getFightingStrength() * pool;
		};
		double bestValue = -1.0;
		for(const CGHeroInstance * h : heroes)
			if(h)
			{
				const double v = value(h);
				if(v > bestValue)
				{
					bestValue = v;
					best = h;
				}
			}
		if(current && best && best != current && bestValue < 1.3 * value(current))
			best = current;
	}
	else
	{
		for(const CGHeroInstance * h : cb.getHeroesInfo())
			if(h && (!best || h->getTotalStrength() > best->getTotalStrength()))
				best = h;
		// Keep the incumbent unless another hero is plainly stronger, so the role
		// (and the army that flows to it) does not swap on one week's recruits.
		if(current && best && best != current
			&& double(best->getTotalStrength()) < 1.3 * double(current->getTotalStrength()))
			best = current;
	}
	const int32_t id = best ? best->id.getNum() : -1;
	if(id != mainHero_)
	{
		mainHero_ = id;
		if(best)
			host_.logLine("   V2 MAIN " + best->getNameTranslated() + " (army "
				+ fmt0(armyOf(best)) + ", level " + std::to_string(best->level) + ")"
				+ " cls=" + HeroClassID::encode(best->getHeroClassID().getNum())
				+ (s_.on("MH") ? " mh=" + fmt0(heroWorth(best)) : std::string()));
	}
	host_.setMainHero(mainHero_);
}

std::vector<Target> Engine::proposeTargets()
{
	CCallback & cb = host_.game();
	const PlayerColor me = host_.me();
	std::vector<Target> out;
	const CGHeroInstance * main = mainHero_ >= 0 ? cb.getHero(ObjectInstanceID(mainHero_)) : nullptr;
	double knownValue = 0.0;

	for(const CGObjectInstance * obj : cb.getAllVisitableObjs())
	{
		if(!obj)
			continue;
		const bool own = obj->tempOwner == me;
		Target t;
		t.id = obj->id;
		t.tile = obj->visitablePos();
		t.name = obj->getObjectName();

		if(const auto * hero = dynamic_cast<const CGHeroInstance *>(obj))
		{
			if(own || !hero->tempOwner.isValidPlayer())
				continue;
			t.kind = Target::Kind::EnemyHero;
			t.reward = s_.enemyArmyWorth * armyOf(hero) + s_.heroKillBonus;
			out.push_back(t);
			continue;
		}
		if(const auto * town = dynamic_cast<const CGTownInstance *>(obj))
		{
			if(own)
			{
				t.kind = Target::Kind::OwnTown;
				t.reward = double(town->getArmyStrength());   // the garrison pool
			}
			else
				t.kind = Target::Kind::EnemyTown;
			out.push_back(t);
			continue;
		}
		if(obj->ID == Obj::MONSTER)
		{
			t.kind = Target::Kind::Monster;
			out.push_back(t);
			continue;
		}
		// Everything else is worth whatever the valuation says it is to the
		// hero that would take it; scoring asks per hero.
		const bool candidate = dynamic_cast<const CGMine *>(obj) || dynamic_cast<const CGResource *>(obj)
			|| dynamic_cast<const CGDwelling *>(obj) || dynamic_cast<const CGArtifact *>(obj)
			|| dynamic_cast<const Rewardable::Interface *>(obj) || obj->ID == Obj::PRISON;
		if(!candidate)
			continue;
		if(own && !dynamic_cast<const CGDwelling *>(obj))
			continue;
		t.kind = Target::Kind::Visit;
		if(main)
		{
			// Its worth to the main hero now: the onward index reads it, and a
			// weekly object already taken this week is worth nothing to it.
			t.reward = std::max(0.0, visitValue(obj, main));
			if(!discovered_.count(obj->id.getNum()))
			{
				discovered_[obj->id.getNum()] = t.reward;
				discoveredSum_ += t.reward;
			}
		}
		out.push_back(t);
	}

	// Gather: each support hero may walk its army to the main hero.
	if(main)
		for(const CGHeroInstance * h : cb.getHeroesInfo())
		{
			if(!h || h == main)
				continue;
			const bool bs = s_.on("BS");
			const double army = armyOf(h);
			const double gain = bs ? reinforcement(*main, {h}) : army;
			if(bs ? ((gain < 0.1 * armyOf(main) && gain < 20000.0) || gain < 500.0)
				: army < std::max(300.0, 0.08 * armyOf(main)))
				continue;
			// A hand-over that moved nothing (the main hero's seven slots hold
			// other creatures, and none of ours beats its weakest) benches the
			// job for three days; otherwise it wins every pass and the hero
			// stands beside the main hero all day (V2M1S map 16, days 26 to 45:
			// three heroes, 15 passes a day, the same 26636 never handed over).
			const auto failed = gatherFailed_.find(h->id.getNum());
			if(failed != gatherFailed_.end() && day_ - failed->second < (bs ? 1 : 3))
				continue;
			Target t;
			t.kind = Target::Kind::Gather;
			t.id = main->id;
			t.tile = main->visitablePos();
			t.onlyHero = h->id.getNum();
			t.reward = s_.gatherWorth * gain;
			t.name = "army to " + main->getNameTranslated();
			out.push_back(t);
		}

	proposeExplore(out, knownValue);
	return out;
}

void Engine::proposeExplore(std::vector<Target> & out, double knownValue)
{
	// Frontier tiles: seen, open, with unseen ground beside them. Each is
	// worth the unseen tiles inside a sight radius of it, counted with a
	// summed-area table so the whole frontier costs one pass over the map.
	// The worth of an unseen tile scales with what the seen ground has turned
	// out to hold.
	CCallback & cb = host_.game();
	const int3 size = cb.getMapSize();
	const int W = size.x, H = size.y;
	visLevels_.assign(size.z, std::vector<uint8_t>(W * H, 0));
	int visible = 0;
	for(int z = 0; z < size.z; ++z)
		for(int y = 0; y < H; ++y)
			for(int x = 0; x < W; ++x)
				if(cb.isVisible(int3(x, y, z)))
				{
					visLevels_[z][y * W + x] = 1;
					++visible;
				}
	const auto & visLevels = visLevels_;
	// What the seen ground held when it was first seen, per seen tile. The
	// value still lying on it fell as heroes collected it, so exploring lost
	// to the leftovers nearby: by day 28 of the M1 gate (V2M1T) our heroes had
	// seen 0.78 of the tiles Nullkiller's had, by day 56 0.71.
	// sw_BX (v2-exp-BX): what seen ground has paid (completed visits' worth
	// per seen tile, with a prior), instead of what it held when first seen.
	const double density = (s_.on("BX") || s_.on("CG"))
		? std::clamp((s_.densityPrior * s_.densityPriorTiles + 0.5 * (s_.on("CG") ? pickupPaid_ : paidSum_))
			/ (s_.densityPriorTiles + double(std::max(1, visible))), 5.0, 150.0)
		: std::clamp(0.5 * discoveredSum_ / std::max(1, visible), 5.0, 150.0);
	density_ = density;
	const int R = 5;
	for(int z = 0; z < size.z; ++z)
	{
		const std::vector<uint8_t> & vis = visLevels[z];
		auto seen = [&](int x, int y) { return x >= 0 && y >= 0 && x < W && y < H && vis[y * W + x]; };
		std::vector<int> fog((W + 1) * (H + 1), 0);
		auto at = [&](int x, int y) -> int & { return fog[y * (W + 1) + x]; };
		for(int y = 0; y < H; ++y)
			for(int x = 0; x < W; ++x)
				at(x + 1, y + 1) = (vis[y * W + x] ? 0 : 1)
					+ at(x, y + 1) + at(x + 1, y) - at(x, y);
		auto unseenAround = [&](int cx, int cy)
		{
			const int x0 = std::max(0, cx - R), y0 = std::max(0, cy - R);
			const int x1 = std::min(W, cx + R + 1), y1 = std::min(H, cy + R + 1);
			return at(x1, y1) - at(x0, y1) - at(x1, y0) + at(x0, y0);
		};
		// Coarse grid of frontier picks, one per 6x6 cell, so the target list
		// stays short and two heroes do not chase the same strip.
		const int CELL = 6;
		for(int gy = 0; gy < H; gy += CELL)
			for(int gx = 0; gx < W; gx += CELL)
			{
				int bestGain = 0;
				int3 bestTile;
				for(int y = gy; y < std::min(H, gy + CELL); ++y)
					for(int x = gx; x < std::min(W, gx + CELL); ++x)
					{
						const int3 p(x, y, z);
						if(!vis[y * W + x])
							continue;
						const TerrainTile * tile = cb.getTile(p, false);
						if(!tile || tile->blocked() || tile->isWater())
							continue;
						bool edge = false;
						for(int dy = -1; dy <= 1 && !edge; ++dy)
							for(int dx = -1; dx <= 1 && !edge; ++dx)
							{
								const int qx = x + dx, qy = y + dy;
								if(qx >= 0 && qy >= 0 && qx < W && qy < H && !seen(qx, qy))
									edge = true;
							}
						if(!edge)
							continue;
						const int gain = unseenAround(x, y);
						if(gain > bestGain)
						{
							bestGain = gain;
							bestTile = p;
						}
					}
				if(bestGain < 8)
					continue;
				Target t;
				t.kind = Target::Kind::Explore;
				t.id = ObjectInstanceID();
				t.tile = bestTile;
				t.reward = density * double(bestGain);
				t.name = "unseen ground (" + std::to_string(bestGain) + " tiles)";
				out.push_back(t);
			}
	}

	// A two-way monolith or a subterranean gate whose other end nobody of ours
	// has seen. The channel reads impassable until then, so no path runs
	// through it and the ground beyond is in no frontier: stepping in is the
	// only way to find it. Worth a full sight radius of unseen ground. In
	// V2M1AG and AI (60 games) Nullkiller's heroes made 48 one-day jumps of 30
	// tiles or more on the three maps with monoliths, ours 1.
	const int sightArea = (2 * R + 1) * (2 * R + 1);
	for(const CGObjectInstance * obj : cb.getAllVisitableObjs())
	{
		if(!obj || (obj->ID != Obj::MONOLITH_TWO_WAY && obj->ID != Obj::SUBTERRANEAN_GATE))
			continue;
		const auto * port = dynamic_cast<const CGTeleport *>(obj);
		if(!port || !port->isEntrance() || !cb.isVisible(obj->visitablePos()))
			continue;
		bool otherEndSeen = false;
		for(const ObjectInstanceID & exit : cb.getTeleportChannelExits(port->channel, host_.me()))
			if(exit != obj->id)
				otherEndSeen = true;
		if(otherEndSeen)
			continue;
		Target t;
		t.kind = Target::Kind::Explore;
		t.id = obj->id;
		t.tile = obj->visitablePos();
		t.reward = density * double(sightArea);
		t.name = "unseen ground through " + obj->getObjectName();
		out.push_back(t);
	}
}

double Engine::xpScale(const CGHeroInstance * hero) const
{
	return hero && hero->id.getNum() == mainHero_ ? s_.xpScaleMain : s_.xpScaleSupport;
}

double Engine::levelWorth(const CGHeroInstance * hero) const
{
	// One level, or one primary skill point, is about 5 percent more damage
	// dealt or 2.5 percent less taken for the rest of the game, on an army
	// that grows (about threefold over the next weeks, measured on both
	// sides): priced at 5 percent of three times today's army for the main
	// hero (a quarter of that for the others), with a floor so an early level
	// is not worth nothing.
	return xpScale(hero) * 0.05 * std::max(4000.0, 3.0 * armyOf(hero));
}

double Engine::xpWorth(const CGHeroInstance * hero, double xp)
{
	// The legacy price is (xp / experience to the next level) x 5 percent of
	// the army; the share of a level is recovered from it and priced at
	// levelWorth.
	if(!hero || xp <= 0.0)
		return 0.0;
	const double legacy = host_.xpValue(hero, xp);
	const double levelShare = legacy / (0.05 * std::max(1.0, armyOf(hero)));
	return levelShare * levelWorth(hero);
}

double Engine::visitValue(const CGObjectInstance * obj, const CGHeroInstance * hero)
{
	if(!obj || !hero)
		return 0.0;
	const PlayerColor me = host_.me();
	auto price = [](int res) -> double
	{
		if(res == GameResID(EGameResID::GOLD).getNum())
			return 1.0;
		if(res == GameResID(EGameResID::WOOD).getNum() || res == GameResID(EGameResID::ORE).getNum())
			return 100.0;
		return 200.0;
	};
	auto need = [&](int res) -> double
	{
		const double cap = res == GameResID(EGameResID::GOLD).getNum() ? s_.goldNeedCap : s_.needCap;
		return std::clamp(host_.resourceNeed(res), 1.0, cap);
	};
	constexpr double APG = 1.2;
	constexpr double RATE = 0.03;
	const double annuity = (1.0 - std::pow(1.0 + RATE, -host_.horizonDays())) / RATE;

	// A mine or a pile: what it yields, priced up by how badly the resource
	// is needed now (a building waiting on ore makes ore the scarce thing).
	if(const auto * mine = dynamic_cast<const CGMine *>(obj))
	{
		if(mine->tempOwner == me)
			return 0.0;
		const int res = mine->producedResource.getNum();
		const double deny = mine->tempOwner.isValidPlayer() ? 2.0 : 1.0;
		return double(mine->producedQuantity) * price(res) * APG * annuity * need(res) * deny;
	}
	if(const auto * pile = dynamic_cast<const CGResource *>(obj))
	{
		const int res = pile->resourceID().getNum();
		return double(pile->getAmount()) * price(res) * APG * need(res);
	}

	// A visit this hero (or this week, this side) has already made gives
	// nothing more; the legacy price does not check that.
	if(!dynamic_cast<const CGDwelling *>(obj) && obj->wasVisited(hero))
		return 0.0;
	double value = host_.worth(obj, hero);
	// The legacy price counts experience at one times and primary skills not
	// at all; both make the hero that fights stronger for the rest of the game.
	if(const auto * rw = dynamic_cast<const Rewardable::Interface *>(obj))
	{
		double extra = 0.0;
		for(ui32 index : rw->getAvailableRewards(hero, Rewardable::EEventType::EVENT_FIRST_VISIT))
		{
			if(index >= rw->configuration.info.size())
				continue;
			const auto & reward = rw->configuration.info[index].reward;
			double e = xpWorth(hero, double(reward.heroExperience)) - host_.xpValue(hero, double(reward.heroExperience));
			if(s_.on("HQ"))
			{
				// sw_HQ: a permanent attack point is worth 5% of the main army,
				// a defence point 2.5%; to any other hero the points are worth
				// nothing, so they are left for the main hero.
				if(hero->id.getNum() == mainHero_)
				{
					const double army = armyOf(hero);
					size_t k = 0;
					for(si32 points : reward.primary)
					{
						const double p = double(std::max(0, points));
						e += k == 0 ? p * 0.05 * army : k == 1 ? p * 0.025 * army : p * levelWorth(hero);
						++k;
					}
				}
			}
			else
				for(si32 points : reward.primary)
					e += double(std::max(0, points)) * levelWorth(hero);
			extra = std::max(extra, e);
		}
		value += extra;
	}
	return value;
}

double Engine::onwardValue(const CGHeroInstance * hero, const int3 & tile) const
{
	// What lies just past a visit, seen from the hero: visits within the
	// radius of it and further from the hero than it is, nearer ones counting
	// more. Days on several visits covered 7.3 tiles to single-target days'
	// 12.5 to 16 (V2M1Y, AC, AD): heroes hopped about a cluster, nearest first.
	if(!hero || s_.onwardShare <= 0.0)
		return 0.0;
	const int3 from = hero->visitablePos();
	const int reach = chebyshev(from, tile);
	const int R = s_.onwardRadius;
	double sum = 0.0;
	for(int cy = (tile.y - R) / 8 - 1; cy <= (tile.y + R) / 8; ++cy)
		for(int cx = (tile.x - R) / 8 - 1; cx <= (tile.x + R) / 8; ++cx)
		{
			const auto cell = onward_.find({cx, cy, tile.z});
			if(cell == onward_.end())
				continue;
			for(const auto & [p, v] : cell->second)
			{
				if(p == tile)
					continue;
				const int d = chebyshev(tile, p);
				if(d > R || chebyshev(from, p) <= reach)
					continue;
				sum += v * (1.0 - double(d) / double(R + 1));
			}
		}
	return s_.onwardShare * sum;
}

double Engine::gateValue(const CPathsInfo * paths, const int3 & guard)
{
	// A guard that stands in a passage is worth the ground it shuts off. From
	// the guard's tile, count the open or unseen tiles the hero cannot reach
	// today (the far side), flooding outward through such tiles and stopping
	// at ground the hero can already reach. A roadside stack with reachable
	// ground all round opens nothing.
	if(!paths || visLevels_.empty() || guard.z < 0 || guard.z >= int(visLevels_.size()))
		return 0.0;
	CCallback & cb = host_.game();
	const int3 size = cb.getMapSize();
	const int W = size.x, H = size.y;
	const std::vector<uint8_t> & vis = visLevels_[guard.z];
	auto reachable = [&](const int3 & p)
	{
		const CGPathNode * n = paths->getPathInfo(p);
		return n && n->reachable();
	};
	auto open = [&](const int3 & p)
	{
		if(!vis[p.y * W + p.x])
			return true;   // unseen: counted as open ground
		const TerrainTile * t = cb.getTile(p, false);
		return t && !t->blocked() && !t->isWater();
	};
	std::vector<int3> frontier;
	std::set<int3> seenSet;
	seenSet.insert(guard);
	for(int dy = -1; dy <= 1; ++dy)
		for(int dx = -1; dx <= 1; ++dx)
		{
			const int3 q(guard.x + dx, guard.y + dy, guard.z);
			if((dx || dy) && q.x >= 0 && q.y >= 0 && q.x < W && q.y < H && !reachable(q) && open(q))
			{
				frontier.push_back(q);
				seenSet.insert(q);
			}
		}
	int count = 0, unseen = 0;
	constexpr int LIMIT = 600, UNSEEN_CAP = 121;
	// sw_BO (v2-exp-BO): unseen tiles behind the guard count at most 121.
	const bool bo = s_.on("BO");
	for(size_t i = 0; i < frontier.size() && count < LIMIT && (!bo || i < size_t(4 * LIMIT)); ++i)
	{
		const int3 p = frontier[i];
		if(!bo || vis[p.y * W + p.x])
			++count;
		else if(unseen < UNSEEN_CAP)
		{
			++unseen;
			++count;
		}
		for(int dy = -1; dy <= 1; ++dy)
			for(int dx = -1; dx <= 1; ++dx)
			{
				const int3 q(p.x + dx, p.y + dy, p.z);
				if((!dx && !dy) || q.x < 0 || q.y < 0 || q.x >= W || q.y >= H || seenSet.count(q))
					continue;
				seenSet.insert(q);
				if(!reachable(q) && open(q))
					frontier.push_back(q);
			}
	}
	return 0.5 * density_ * double(count);
}

// sw_CJ (v2-exp-CJ a8aebe9), lifted verbatim.
double Engine::clusterValue(const CPathsInfo * paths, const int3 & guard, const CGHeroInstance * hero,
	const CGObjectInstance * guardObj)
{
	// The known objects this guard shuts off, valued as Nullkiller values the
	// cluster a blocker seals (PriorityEvaluator.cpp 1048-1095, UNLOCK_CLUSTER):
	// best first, each divided by 1, 2, 4 and 8 for the first four, a town's
	// conquest worth added whole. The ground: seen, open tiles no route of the
	// hero's reaches, flooded from the guard and stopped at another guard's
	// zone, so a pile behind its own separate guard is not credited here.
	// Unseen ground is worth nothing (gateValue priced it at the explore
	// density, 45,000 for any guard before a large region at the cap).
	if(!paths || !hero || visLevels_.empty() || guard.z < 0 || guard.z >= int(visLevels_.size()))
		return 0.0;
	if(clusterDay_ != day_)
	{
		clusterCache_.clear();
		clusterDay_ = day_;
	}
	const auto key = std::make_pair(hero->id.getNum(), guard);
	const auto hit = clusterCache_.find(key);
	if(hit != clusterCache_.end())
		return hit->second;

	CCallback & cb = host_.game();
	const int3 size = cb.getMapSize();
	const int W = size.x, H = size.y;
	const std::vector<uint8_t> & vis = visLevels_[guard.z];
	auto inMap = [&](const int3 & q) { return q.x >= 0 && q.y >= 0 && q.x < W && q.y < H; };
	auto reachable = [&](const int3 & q)
	{
		const CGPathNode * n = paths->getPathInfo(q);
		return n && n->reachable();
	};
	auto openSeen = [&](const int3 & q)
	{
		if(!vis[q.y * W + q.x])
			return false;
		const TerrainTile * t = cb.getTile(q, false);
		return t && !t->blocked() && !t->isWater();
	};
	auto otherGuard = [&](const int3 & q)
	{
		const CArmedInstance * g = host_.guardOnStep(q, hero);
		return g && g != guardObj;
	};
	std::vector<int3> frontier;
	std::set<int3> seenSet;
	std::set<int32_t> objects;
	auto collect = [&](const int3 & q)
	{
		if(!vis[q.y * W + q.x])
			return;
		for(const CGObjectInstance * obj : cb.getVisitableObjs(q, false))
			if(obj && obj != guardObj)
				objects.insert(obj->id.getNum());
	};
	seenSet.insert(guard);
	for(int dy = -1; dy <= 1; ++dy)
		for(int dx = -1; dx <= 1; ++dx)
		{
			const int3 q(guard.x + dx, guard.y + dy, guard.z);
			if((!dx && !dy) || !inMap(q))
				continue;
			seenSet.insert(q);
			if(!reachable(q) && openSeen(q) && !otherGuard(q))
				frontier.push_back(q);
			else if(!reachable(q))
				collect(q);
		}
	constexpr size_t LIMIT = 4000;
	for(size_t i = 0; i < frontier.size() && i < LIMIT; ++i)
	{
		const int3 p = frontier[i];
		collect(p);
		for(int dy = -1; dy <= 1; ++dy)
			for(int dx = -1; dx <= 1; ++dx)
			{
				const int3 q(p.x + dx, p.y + dy, p.z);
				if((!dx && !dy) || !inMap(q) || seenSet.count(q))
					continue;
				seenSet.insert(q);
				if(reachable(q))
					continue;
				if(openSeen(q) && !otherGuard(q))
					frontier.push_back(q);
				else
					collect(q);   // a pile, a mine or a town on a blocked tile beside the ground
			}
	}

	std::vector<double> values;
	double conquest = 0.0;
	for(int32_t id : objects)
	{
		const CGObjectInstance * obj = cb.getObj(ObjectInstanceID(id), false);
		if(!obj || obj->ID == Obj::MONSTER || obj->ID == Obj::HERO)
			continue;
		if(const auto * town = dynamic_cast<const CGTownInstance *>(obj))
		{
			if(town->tempOwner != host_.me())
				conquest += std::max(0.0, host_.worth(obj, hero));
			continue;
		}
		const bool candidate = dynamic_cast<const CGMine *>(obj) || dynamic_cast<const CGResource *>(obj)
			|| dynamic_cast<const CGDwelling *>(obj) || dynamic_cast<const CGArtifact *>(obj)
			|| dynamic_cast<const Rewardable::Interface *>(obj) || obj->ID == Obj::PRISON;
		if(!candidate)
			continue;
		const double v = visitValue(obj, hero);
		if(v > 0.0)
			values.push_back(v);
	}
	std::sort(values.begin(), values.end(), std::greater<double>());
	double value = conquest;
	double weight = 1.0;
	for(size_t i = 0; i < values.size() && i < 4; ++i, weight *= 0.5)
		value += weight * values[i];
	clusterCache_[key] = value;
	return value;
}

bool Engine::surroundingsSeen(const int3 & tile)
{
	// A guard hidden in the fog is not priced; a job is only taken once the
	// ground around it is in sight. Walking closer (or exploring) shows it.
	CCallback & cb = host_.game();
	for(int dy = -1; dy <= 1; ++dy)
		for(int dx = -1; dx <= 1; ++dx)
		{
			const int3 q(tile.x + dx, tile.y + dy, tile.z);
			if(cb.isInTheMap(q) && !cb.isVisible(q))
				return false;
		}
	return true;
}

void Engine::logDanger(const CGHeroInstance * hero, const Target & t)
{
	// sw_DL (log only, October 26th): where the hero really stopped and what the danger rules say there, for every
	// remembered foe near it. DRAFT-seen-killer-deaths.md: 124 of 158 field-hero deaths in the DW panels were to a
	// NULLKILLER hero already seen at dawn, and the logs had no stop tile (hero_deaths_20261022.md: half walked toward it).
	if(!hero)
		return;
	const int3 end = hero->visitablePos();
	const double ours = armyOf(hero);
	const int ourA = hero->getPrimSkillLevel(PrimarySkill::ATTACK);
	const int ourD = hero->getPrimSkillLevel(PrimarySkill::DEFENSE);
	auto mod = [](int diff) { return diff >= 0 ? std::min(1.0 + 0.05 * diff, 4.0) : std::max(1.0 + 0.025 * diff, 0.3); };
	for(const FoeInfo & f : host_.foes())
	{
		const int dist = chebyshev(f.pos, end);
		const int reach = std::max(1, f.reach);
		if(dist > 2 * reach * (1 + std::max(0, f.ageDays)))
			continue;
		const std::vector<FoeInfo> one{f};
		const double adj = f.strength * mod(f.attack - ourD) / mod(ourA - f.defence);
		std::ostringstream o;
		o << "   V2 DL d" << day_ << " " << hero->getNameTranslated() << " end=" << end.toString() << " army=" << fmt0(ours)
		  << " " << ourA << "/" << ourD << " job=" << kindName(t.kind) << " target=" << t.tile.toString()
		  << " | foe " << f.id << " at " << f.pos.toString() << (f.pos.z == end.z ? " same" : " other")
		  << " age=" << f.ageDays << " reach=" << reach << " dist=" << dist << " raw=" << fmt0(f.strength)
		  << " adj=" << fmt0(adj) << " end:for=" << dangerousFor(hero, end, one) << " ev=" << dangerousEV(hero, end, one)
		  << " target:for=" << dangerousFor(hero, t.tile, one) << " ev=" << dangerousEV(hero, t.tile, one);
		host_.logLine(o.str());
	}
}

bool Engine::dangerousFor(const CGHeroInstance * hero, const int3 & tile,
	const std::vector<FoeInfo> & foes) const
{
	const double ours = armyOf(hero);
	for(const FoeInfo & f : foes)
	{
		if(f.ageDays > 1 || f.strength <= ours || (f.pos.z != tile.z && !s_.on("XL")))
			continue;
		// sw_XL: a foe on the other level counts at its shortest known crossing (eval/LevelReach.h).
		const int d = f.pos.z == tile.z ? chebyshev(f.pos, tile) : omniai::viaPassages(f.pos, tile, xlPassages_);
		if(d != INT_MAX && d <= f.reach * (1 + f.ageDays))
			return true;
	}
	return false;
}

bool Engine::dangerousEV(const CGHeroInstance * hero, const int3 & tile,
	const std::vector<FoeInfo> & foes) const
{
	// FINISH-BI (October 14th): 93 of 116 losses end in one fight where
	// Nullkiller's main hero, with a median 0.54 of its army against ours
	// but three times the attack and defence, catches the field hero.
	// The raw-army rule above called those foes safe.
	if(!hero)
		return false;
	const double ours = armyOf(hero);
	const int ourA = hero->getPrimSkillLevel(PrimarySkill::ATTACK);
	const int ourD = hero->getPrimSkillLevel(PrimarySkill::DEFENSE);
	// The battle damage rule: +5% a point of attack over defence (to +300%),
	// -2.5% a point of defence over attack (to -70%).
	auto mod = [](int diff) { return diff >= 0 ? std::min(1.0 + 0.05 * diff, 4.0) : std::max(1.0 + 0.025 * diff, 0.3); };
	for(const FoeInfo & f : foes)
	{
		if(f.ageDays > 3 || (f.pos.z != tile.z && !s_.on("XL")))
			continue;
		const double eff = f.strength * mod(f.attack - ourD) / mod(ourA - f.defence);
		if(eff <= 0.8 * ours)
			continue;
		const int d = f.pos.z == tile.z ? chebyshev(f.pos, tile) : omniai::viaPassages(f.pos, tile, xlPassages_);
		if(d != INT_MAX && d <= f.reach * (1 + f.ageDays))
			return true;
	}
	return false;
}

bool Engine::scoreOne(const CGHeroInstance * hero, const CPathsInfo * paths, const Target & t,
	Option & out)
{
	if(!hero || !paths)
		return false;
	if(t.onlyHero >= 0 && t.onlyHero != hero->id.getNum())
		return false;
	if(blocked_.count({hero->id.getNum(), t.tile}))
		return false;
	// A visit the hero already made and that did not use the object up is
	// not repeated for a week (a refused dialog, a reward it cannot take).
	if(t.kind == Target::Kind::Visit)
	{
		auto v = visited_.find({hero->id.getNum(), t.tile});
		if(v != visited_.end() && day_ - v->second < 7)
			return false;
	}
	const bool isMain = hero->id.getNum() == mainHero_;
	const CGPathNode * node = paths->getPathInfo(t.tile);
	if(!node || !node->reachable())
		return false;
	if(s_.on("CC") && !stopGuards_.empty())
		for(const CGPathNode * n = node; n; n = n->theNodeBefore)
			if(stopGuards_.count({hero->id.getNum(), hero->convertToVisitablePos(n->coord)}))
				return false;
	const double maxMp = double(std::max(1, hero->movementPointsLimit(true)));
	const double days = double(node->turns)
		+ std::clamp(1.0 - double(node->moveRemains) / maxMp, 0.0, 1.0);
	if(days > s_.horizonDays)
		return false;

	double reward = 0.0, loss = 0.0;
	const double army = armyOf(hero);
	auto priceFight = [&](const CArmedInstance * foe) -> bool
	{
		if(!foe)
			return true;
		const FightEstimate e = host_.estimate(hero, foe);
		if(!e.win || e.kept < 1.0 - s_.lossBudget)
			return false;
		loss += (1.0 - e.kept) * army;
		return true;
	};

	CCallback & cb = host_.game();
	const CGObjectInstance * obj = t.id.hasValue() ? cb.getObj(t.id, false) : nullptr;
	switch(t.kind)
	{
		case Target::Kind::Visit:
		{
			if(!obj)
				return false;
			if(!surroundingsSeen(t.tile))
				return false;
			reward = visitValue(obj, hero);
			if(reward <= 0.0)
				return false;
			if(!priceFight(host_.guardAt(t.tile, hero)))
			{
				// sw_HD (October 26th): the loss budget refused the guard; an income object of 1,000 a day or more is
				// still taken (gold mines: 1,000 a day or more) at an estimate of 0.55 or better when it is worth twice the expected loss and nobody
				// seen can punish the hero after the fight (eval/GuardBudget.h). NK1-FOG: first gold mine held by
				// dawn 28 in 26 of 80 games against NULLKILLER's 49, losses equal.
				const auto * mine = dynamic_cast<const CGMine *>(obj);
				const CArmedInstance * guard = host_.guardAt(t.tile, hero);
				if(!s_.on("HD") || !mine || !guard || mine->tempOwner == hero->tempOwner)
					return false;
				const bool gold = mine->producedResource == GameResID(EGameResID::GOLD);
				const bool woodOrOre = mine->producedResource == GameResID(EGameResID::WOOD)
					|| mine->producedResource == GameResID(EGameResID::ORE);
				const double daily = omniai::dailyGoldEquivalent(gold, woodOrOre, int(mine->producedQuantity));
				const FightEstimate e = host_.estimate(hero, guard);
				if(!omniai::incomeGuardFight(e.win, e.kept, daily, reward, army, xpStepSafe(t.tile, 0.8 * army * e.kept)))
					return false;
				loss += (1.0 - e.kept) * army;
				// The walk re-checks every guarded step against the budget (V2 STOP); this guard passes it today.
				if(hdDay_ != day_)
				{
					hdAdmitted_.clear();
					hdDay_ = day_;
				}
				hdAdmitted_[{hero->id.getNum(), guard->id.getNum()}] = t.tile;   // the mine this admission is for
				if(hdLogged_.insert({day_, t.tile}).second)
					host_.logLine("   V2 HD d" + std::to_string(day_) + " " + hero->getNameTranslated() + " may fight the guard of "
						+ obj->getObjectName() + " at (" + std::to_string(t.tile.x) + " " + std::to_string(t.tile.y) + " "
						+ std::to_string(t.tile.z) + "): kept " + std::to_string(int(e.kept * 100)) + "%, worth "
						+ std::to_string(int(reward)) + ", loss " + std::to_string(int((1.0 - e.kept) * army)));
			}
			reward += onwardValue(hero, t.tile);
			break;
		}
		case Target::Kind::Monster:
		{
			const auto * armed = dynamic_cast<const CArmedInstance *>(obj);
			if(!armed)
				return false;
			double xp = 0.0;
			for(const auto & slot : armed->Slots())
				if(slot.second && slot.second->getCreature())
					xp += double(slot.second->getCount()) * double(slot.second->getCreature()->getMaxHealth());
			reward = xpWorth(hero, xp) + (s_.on("CJ") ? clusterValue(paths, t.tile, hero, armed)
				: host_.pocketBehind(t.tile, hero) + gateValue(paths, t.tile));
			if(reward <= 0.0)
				return false;
			if(s_.on("XP") && isMain)
			{
				// sw_XP parts 2 and 3: the main hero's own price of a neutral
				// fight, one estimate for both.
				const FightEstimate e = host_.estimate(hero, armed);
				// The step (pass 85, point 2): only when no seen enemy hero that
				// can reach the tile would still beat what is left after the fight.
				const bool step = xpIdle_ >= 2 && e.win && e.kept < 1.0 - s_.lossBudget && e.kept >= 0.50
					&& xpStepSafe(t.tile, army * e.kept);
				if(!e.win || (e.kept < 1.0 - s_.lossBudget && !step))
					return false;
				if(step)
					++xpSteps_;
				loss += (1.0 - e.kept) * army;
				// Not while walking to another target (pass 85, point 3): the
				// doubled price could otherwise outbid momentum every pass.
				const auto lt = lastTile_.find(hero->id.getNum());
				const bool walking = lt != lastTile_.end() && lt->second != t.tile && lt->second != hero->visitablePos();
				if(!walking && e.kept >= 0.95 && (!xpGuard_ || days <= 2.0))
				{
					reward += xpWorth(hero, xp);
					++xpSafe_;
				}
			}
			else if(!priceFight(armed))
				return false;
			break;
		}
		case Target::Kind::OwnTown:
		{
			// The main hero collects a garrison worth the walk; a support hero
			// fetches one to carry to the main hero when the main hero is not
			// coming for it itself (Gather takes it the rest of the way).
			if(hero->visitablePos() == t.tile)
				return false;
			// Another of ours in the doorway: the walk ends beside it, if it
			// ends today; one arriving later finds the doorway as it is then
			// (most doorway heroes are a fresh hire on its way out).
			if(const auto * town = dynamic_cast<const CGTownInstance *>(obj))
				if(town->getVisitingHero() && town->getVisitingHero() != hero && node->turns == 0)
					return false;
			// A hero already walking to this town keeps the job at half the
			// pool it needed to start: the pool moves with every purchase and
			// every pickup, and a walk dropped halfway is a walk wasted (V2M1AC
			// and AD: 93 courier and garrison walks dropped as the pool dipped).
			const auto going = lastTile_.find(hero->id.getNum());
			const double keep = going != lastTile_.end() && going->second == t.tile ? 0.5 : 1.0;
			const CGHeroInstance * main = mainHero_ >= 0 ? cb.getHero(ObjectInstanceID(mainHero_)) : nullptr;
			const double mainArmy = main ? armyOf(main) : army;
			if(isMain)
			{
				// sw_XP part 1: an idle main hero takes a pool down to 5% of its
				// army (V2M1BIF2SM07: 64k-89k sat below the 76k floor for 7 days).
				// Pass 85: the floor grows with the walk (points 1), and no pickup
				// from a town a seen enemy hero is nearer to (point 4).
				const bool xpPickup = s_.on("XP") && xpIdle_ >= 1 && !xpFoeNearer(t.tile, hero);
				const double floorShare = xpPickup ? std::min(0.25, 0.05 * (days + 1.0)) : 0.25;
				if(t.reward < keep * std::max(800.0, floorShare * army))
					return false;
				reward = s_.garrisonWorth * t.reward;
			}
			else
			{
				if(t.reward < keep * std::max(1500.0, 0.05 * mainArmy))
					return false;
				reward = s_.courierWorth * t.reward;
			}
			break;
		}
		case Target::Kind::Gather:
		{
			reward = t.reward;
			break;
		}
		case Target::Kind::Explore:
		{
			reward = t.reward;
			// A monolith or gate (the only explore targets that are objects) is
			// often guarded, and the guard is priced like a visit's: V2M1AK map
			// 07, two heroes walked to one behind Power Liches (58266) every day.
			if(obj && !priceFight(host_.guardAt(t.tile, hero)))
				return false;
			break;
		}
		case Target::Kind::EnemyHero:
		{
			const auto * foe = dynamic_cast<const CArmedInstance *>(obj);
			if(!foe)
				return false;
			const FightEstimate e = host_.estimate(hero, foe);
			if(!e.win || e.kept < 0.6)
				return false;
			loss = (1.0 - e.kept) * army;
			reward = t.reward;
			break;
		}
		case Target::Kind::EnemyTown:
		{
			if(!obj)
				return false;
			reward = host_.worth(obj, hero);
			if(reward <= 0.0)
				return false;
			// Holding no town, a town is the game itself.
			if(cb.getTownsInfo().empty())
				reward = std::max(reward, 10.0 * armyOf(hero)) + 100000.0;
			const auto * town = dynamic_cast<const CArmedInstance *>(obj);
			// A hero inside defends the town even when its garrison is empty, and
			// the garrison count alone did not see it: 43 attacks on an empty
			// garrison with a hero inside in AG, AX, BE and BF (475 games), 22
			// lost, most of them the whole main army (V2M1AXRSM13 day 17: 23229
			// against Lysander, who lost 80). estimate() is estimateSiege, which
			// counts the garrison hero and a hostile visitor.
			bool heroInside = false;
			if(const auto * tw = dynamic_cast<const CGTownInstance *>(obj))
				heroInside = tw->getGarrisonHero()
					|| (tw->getVisitingHero() && tw->getVisitingHero()->tempOwner != hero->tempOwner);
			if(town && (town->getArmyStrength() > 0 || heroInside))
			{
				const FightEstimate e = host_.estimate(hero, town);
				if(!e.win || e.kept < 1.0 - s_.lossBudget)
					return false;
				loss = (1.0 - e.kept) * army;
			}
			if(!priceFight(host_.guardAt(t.tile, hero) == town ? nullptr : host_.guardAt(t.tile, hero)))
				return false;
			break;
		}
	}

	// sw_CK (v2-exp-CK 3cd6ce6): a support hero carrying at least a quarter of
	// the main hero's army hands it over before it spends any in a fight.
	if(s_.on("CK") && loss > 0.0 && !isMain && (t.kind == Target::Kind::Monster || t.kind == Target::Kind::Visit
		|| t.kind == Target::Kind::Explore) && carriesForMain(hero, paths))
	{
		if(loadedLogged_.insert({hero->id.getNum(), day_}).second)
			host_.logLine("   V2 LOADED " + hero->getNameTranslated() + " (" + fmt0(army)
				+ ") goes to the main hero before it fights " + t.name);
		return false;
	}

	// lossWeight: BI 1.0; BK (1501abe) 1.5.
	const double net = reward - s_.lossWeight * loss;
	if(net <= 0.0)
		return false;
	double score = std::pow(net, s_.valueExponent) / (days + 0.25);
	auto last = lastTile_.find(hero->id.getNum());
	if(last != lastTile_.end() && last->second == t.tile)
		score *= s_.momentum;
	out.hero = hero->id.getNum();
	out.reward = reward;
	out.loss = loss;
	out.days = days;
	out.score = score;
	return true;
}

std::vector<Option> Engine::scoreOptions(const std::vector<Target> & targets)
{
	CCallback & cb = host_.game();
	// sw_DL (log only): does new ground still open after the first month? Once a day, for the main hero: explore jobs,
	// guards, guards with a wide gate (gateValue above 100) and how many are within 2 turns, and the widest one.
	if(s_.on("DL") && dlGatesDay_ != day_)
	{
		dlGatesDay_ = day_;
		const CGHeroInstance * mh = cb.getHero(ObjectInstanceID(mainHero_));
		const auto mp = mh ? host_.paths(mh) : nullptr;
		if(mh && mp)
		{
			int explore = 0, guards = 0, wide = 0, near2 = 0;
			double bestGate = 0.0, bestKept = 0.0;
			int3 bestTile(-1, -1, -1);
			for(const Target & t : targets)
			{
				if(t.kind == Target::Kind::Explore)
					++explore;
				if(t.kind != Target::Kind::Monster)
					continue;
				++guards;
				const double g = gateValue(mp.get(), t.tile);
				if(g <= 100.0)
					continue;
				++wide;
				const CGPathNode * node = mp->getPathInfo(t.tile);
				if(node && node->reachable() && node->turns <= 2)
					++near2;
				if(g > bestGate)
				{
					bestGate = g;
					bestTile = t.tile;
					const auto * armed = dynamic_cast<const CArmedInstance *>(cb.getObj(t.id, false));
					bestKept = armed ? host_.estimate(mh, armed).kept : 0.0;
				}
			}
			host_.logLine("   V2 DL GATES d" + std::to_string(day_) + " explore=" + std::to_string(explore)
				+ " guards=" + std::to_string(guards) + " wide=" + std::to_string(wide) + " reachable2=" + std::to_string(near2)
				+ " best=" + bestTile.toString() + " gate=" + fmt0(bestGate) + " kept=" + fmt2(bestKept));
		}
	}
	const std::vector<FoeInfo> foes = host_.foes();
	if(s_.on("XP") || s_.on("HD"))   // sw_HD reads the same foes (xpStepSafe)
		xpFoes_ = foes;
	// sw_XL: the level passages whose both ends we know, entrance to exit, for the danger rules this pass.
	xlPassages_.clear();
	if(s_.on("XL"))
		for(const CGObjectInstance * obj : cb.getAllVisitableObjs())
		{
			if(!obj || (obj->ID != Obj::MONOLITH_TWO_WAY && obj->ID != Obj::SUBTERRANEAN_GATE))
				continue;
			const auto * port = dynamic_cast<const CGTeleport *>(obj);
			if(!port || !port->isEntrance() || !cb.isVisible(obj->visitablePos()))
				continue;
			for(const ObjectInstanceID & exit : cb.getTeleportChannelExits(port->channel, host_.me()))
				if(exit != obj->id)
					if(const CGObjectInstance * out = cb.getObj(exit, false))
						if(out->visitablePos().z != obj->visitablePos().z)
							xlPassages_.emplace_back(obj->visitablePos(), out->visitablePos());
		}
	std::set<int3> ourTowns;
	for(const CGTownInstance * t : cb.getTownsInfo())
		if(t)
			ourTowns.insert(t->visitablePos());

	// The visits on offer, by 8x8 cell, each at its worth to the main hero
	// now, for onwardValue().
	onward_.clear();
	for(const Target & t : targets)
		if(t.kind == Target::Kind::Visit && t.reward > 0.0)
			onward_[{t.tile.x / 8, t.tile.y / 8, t.tile.z}].push_back({t.tile, t.reward});

	std::vector<Option> options;
	// The main hero standing in a threatened town stays there: its army, the
	// garrison it collected on arrival and the walls fight together. Walking
	// out to the next prize is how map 05's only town fell on day 28 (V2M1D).
	const std::vector<TownThreat> threats = host_.threatenedTowns();
	if(mainHero_ >= 0 && !doneToday_.count(mainHero_))
		if(const CGHeroInstance * main = cb.getHero(ObjectInstanceID(mainHero_)))
			for(const TownThreat & threat : threats)
				if(const auto * town = dynamic_cast<const CGTownInstance *>(cb.getObj(ObjectInstanceID(threat.townId), false)))
					if(town->visitablePos() == main->visitablePos())
					{
						doneToday_.insert(mainHero_);
						host_.logLine("   V2 HOLD " + main->getNameTranslated() + " stays in " + town->getNameTranslated()
							+ " (threat " + fmt0(threat.threat) + ")");
					}
	// Once a day, the main hero's view of the monsters in reach: what each
	// fight is predicted to cost and to pay, so a log shows why it fought or
	// did not.
	if(!monsterLogDay_.count(day_) && mainHero_ >= 0)
	{
		monsterLogDay_.insert(day_);
		const CGHeroInstance * main = cb.getHero(ObjectInstanceID(mainHero_));
		const auto shared = main ? host_.paths(main) : nullptr;
		std::ostringstream o;
		int n = 0;
		for(const Target & t : targets)
		{
			if((t.kind != Target::Kind::Monster && t.kind != Target::Kind::EnemyTown) || !shared || n >= 10)
				continue;
			const CGPathNode * node = shared->getPathInfo(t.tile);
			if(!node || !node->reachable() || node->turns > 2)
				continue;
			const auto * armed = dynamic_cast<const CArmedInstance *>(cb.getObj(t.id, false));
			if(!armed)
				continue;
			const FightEstimate e = host_.estimate(main, armed);
			double xp = 0.0;
			for(const auto & slot : armed->Slots())
				if(slot.second && slot.second->getCreature())
					xp += double(slot.second->getCount()) * double(slot.second->getCreature()->getMaxHealth());
			o << " " << (t.kind == Target::Kind::EnemyTown ? "TOWN " : "") << t.name << "(" << fmt0(double(armed->getArmyStrength())) << ")"
			  << (e.win ? " win " : " lose ") << fmt2(e.kept) << " xp " << fmt0(xp)
			  << " r " << fmt0(xpWorth(main, xp) + host_.pocketBehind(t.tile, main))
			  << (s_.on("CJ") ? " cluster " : " gate ") << fmt0(t.kind == Target::Kind::Monster
				? (s_.on("CJ") ? clusterValue(shared.get(), t.tile, main, armed) : gateValue(shared.get(), t.tile)) : 0.0)
			  << " t" << int(node->turns) << ";";
			++n;
		}
		if(n)
			host_.logLine("   V2 MONSTERS d" + std::to_string(day_) + " " + main->getNameTranslated()
				+ " (" + fmt0(armyOf(main)) + "):" + o.str());
	}
	int evDropped = 0, evByStop = 0;
	for(const CGHeroInstance * hero : cb.getHeroesInfo())
	{
		if(!hero || hero->movementPointsRemaining() <= 0 || doneToday_.count(hero->id.getNum()))
			continue;
		const auto shared = host_.paths(hero);
		const CPathsInfo * paths = shared.get();
		if(!paths)
			continue;
		for(size_t i = 0; i < targets.size(); ++i)
		{
			const Target & t = targets[i];
			// Without a town the game is lost in seven days: any town is worth
			// the risk, so the danger rule does not hold heroes back from one.
			const bool townless = ourTowns.empty() && t.kind == Target::Kind::EnemyTown;
			if(!ourTowns.count(t.tile) && t.kind != Target::Kind::EnemyHero && !townless
				&& dangerousFor(hero, t.tile, foes))
				continue;
			// sw_EV: the same exemptions, the skill-aware rule, on the target
			// and on the tile where the hero stops today on its way there.
			if(s_.on("EV") && !ourTowns.count(t.tile) && t.kind != Target::Kind::EnemyHero && !townless)
			{
				bool drop = dangerousEV(hero, t.tile, foes);
				if(!drop)
				{
					const CGPathNode * n = paths->getPathInfo(t.tile);
					while(n && n->turns > 0)
						n = n->theNodeBefore;
					if(n && n->coord != t.tile && !ourTowns.count(n->coord) && dangerousEV(hero, n->coord, foes))
					{
						drop = true;
						++evByStop;
					}
				}
				if(drop)
				{
					++evDropped;
					continue;
				}
			}
			Option o;
			o.target = i;
			if(scoreOne(hero, paths, t, o))
				options.push_back(o);
		}
	}
	if(evDropped)
		host_.logLine("   V2 EV d" + std::to_string(day_) + ": " + std::to_string(evDropped)
			+ " target(s) dropped beyond the raw-army rule, " + std::to_string(evByStop) + " by the stop tile");

	// sw_BT (v2-exp-BT): a hero with another paying job within a day drops its
	// plain explore jobs; monoliths, gates and road frontier stay.
	if(s_.on("BT"))
	{
		std::set<int32_t> paysToday;
		for(const Option & o : options)
			if(targets[o.target].kind != Target::Kind::Explore && o.days <= 1.0 && o.score > 0.0)
				paysToday.insert(o.hero);
		options.erase(std::remove_if(options.begin(), options.end(), [&](const Option & o)
		{
			const Target & t = targets[o.target];
			if(t.kind != Target::Kind::Explore || !paysToday.count(o.hero) || t.id.hasValue())
				return false;
			const TerrainTile * tile = cb.getTile(t.tile, false);
			return !(tile && tile->hasRoad());
		}), options.end());
	}

	// A hero with nothing worth doing goes to the nearest town of ours: it
	// adds to the town's defence, and it is where the next courier job starts.
	// Idle heroes were 4 to 7 percent of all hero-days (V2M1F, V2M1I).
	{
		std::set<int32_t> withJob;
		for(const Option & o : options)
			withJob.insert(o.hero);
		for(const CGHeroInstance * hero : cb.getHeroesInfo())
		{
			if(!hero || withJob.count(hero->id.getNum()) || hero->movementPointsRemaining() <= 0
				|| doneToday_.count(hero->id.getNum()) || ourTowns.count(hero->visitablePos()))
				continue;
			const auto shared = host_.paths(hero);
			if(!shared)
				continue;
			double bestDays = 1e9;
			size_t bestTarget = targets.size();
			for(size_t i = 0; i < targets.size(); ++i)
			{
				if(targets[i].kind != Target::Kind::OwnTown || blocked_.count({hero->id.getNum(), targets[i].tile}))
					continue;
				// A gate another of ours already stands in cannot be entered: the
				// walk ends beside it, and the hero tried again every pass (V2M1S
				// map 07 day 42: Elleshar 12 passes, then Wystan 18, one step each).
				bool gateTaken = false;
				for(const CGHeroInstance * other : cb.getHeroesInfo())
					if(other && other != hero && other->visitablePos() == targets[i].tile)
						gateTaken = true;
				if(gateTaken)
					continue;
				const CGPathNode * node = shared->getPathInfo(targets[i].tile);
				if(!node || !node->reachable())
					continue;
				const double d = double(node->turns) + std::clamp(1.0 - double(node->moveRemains)
					/ double(std::max(1, hero->movementPointsLimit(true))), 0.0, 1.0);
				if(d < bestDays)
				{
					bestDays = d;
					bestTarget = i;
				}
			}
			if(bestTarget < targets.size())
			{
				Option o;
				o.hero = hero->id.getNum();
				o.target = bestTarget;
				o.days = bestDays;
				o.score = 1e-6;
				options.push_back(o);
			}
		}
	}

	// A garrison or courier job pulls a hero off a job it has not reached
	// only at twice that job's score. Town jobs jump as the town code buys into the
	// garrison every pass and as the week's growth lands, and a hero dropped
	// its walk for one: jobs given up for a town job, courier walks dropped as
	// a pool dipped, and the recall below flipping between towns were 38% of
	// the hero-days lost to dropped jobs in V2M1AC and AD (switch_trace.py).
	{
		std::map<int32_t, double> current;   // hero -> score of the unreached job it is walking to
		for(const Option & o : options)
		{
			const auto lt = lastTile_.find(o.hero);
			if(lt == lastTile_.end() || targets[o.target].tile != lt->second)
				continue;
			const CGHeroInstance * h = cb.getHero(ObjectInstanceID(o.hero));
			if(!h || (lt->second.z == h->visitablePos().z && chebyshev(lt->second, h->visitablePos()) <= 2))
				continue;
			current[o.hero] = std::max(current[o.hero], o.score);
		}
		options.erase(std::remove_if(options.begin(), options.end(), [&](const Option & o)
		{
			const auto c = current.find(o.hero);
			return c != current.end() && targets[o.target].kind == Target::Kind::OwnTown
				&& targets[o.target].tile != lastTile_[o.hero] && o.score < s_.townSwitchMargin * c->second;
		}), options.end());
	}

	// A town under threat calls the main hero home, whatever else is on offer.
	// It stays called to the same town while that town is still threatened:
	// the threats are re-read every pass, every recall scored the same, and
	// the main hero was sent from one town to another and back (V2M1AD map
	// 04, days 60-61: Kanan, then Silverspire 78 tiles away; 36 recalls
	// dropped halfway cost 41 hero-days). Among new threats the nearest town
	// wins.
	const CGHeroInstance * main = mainHero_ >= 0 ? cb.getHero(ObjectInstanceID(mainHero_)) : nullptr;
	bool recallStands = false;
	for(const TownThreat & threat : threats)
		if(threat.townId == recallTown_)
			recallStands = true;
	if(!recallStands)
		recallTown_ = -1;
	if(main && main->movementPointsRemaining() > 0 && !doneToday_.count(mainHero_))
		for(const TownThreat & threat : threats)
		{
			if(recallStands && threat.townId != recallTown_)
				continue;
			const auto * town = dynamic_cast<const CGTownInstance *>(cb.getObj(ObjectInstanceID(threat.townId), false));
			if(!town)
				continue;
			for(size_t i = 0; i < targets.size(); ++i)
				if(targets[i].kind == Target::Kind::OwnTown && targets[i].tile == town->visitablePos()
					&& main->visitablePos() != town->visitablePos())
				{
					const auto shared = host_.paths(main);
					const CGPathNode * node = shared ? shared->getPathInfo(town->visitablePos()) : nullptr;
					if(!node || !node->reachable())
						continue;
					Option o;
					o.hero = main->id.getNum();
					o.target = i;
					o.reward = host_.worth(town, main);
					o.days = double(node->turns) + 0.5;
					o.score = 1e12 / (1.0 + o.days);   // defending outranks every gain; the nearest town first
					options.push_back(o);
				}
		}
	return options;
}

std::vector<Option> Engine::assign(std::vector<Option> options, const std::vector<Target> & targets)
{
	// Greedy assignment: best pair first, each hero once, each target once
	// (a hero's own Gather job aside, which no one else can take anyway).
	std::sort(options.begin(), options.end(),
		[](const Option & a, const Option & b) { return a.score > b.score; });
	std::set<int32_t> heroesTaken;
	std::set<int3> tilesTaken;
	std::vector<Option> plan;
	for(const Option & o : options)
	{
		if(heroesTaken.count(o.hero))
			continue;
		const Target & t = targets[o.target];
		const bool exclusive = t.kind != Target::Kind::Gather;
		if(exclusive && tilesTaken.count(t.tile))
			continue;
		// Two explorers do not head for the same patch of fog.
		if(t.kind == Target::Kind::Explore)
		{
			bool near = false;
			for(const Option & p : plan)
				if(targets[p.target].kind == Target::Kind::Explore
					&& targets[p.target].tile.z == t.tile.z
					&& chebyshev(targets[p.target].tile, t.tile) <= 12)
					near = true;
			if(near)
				continue;
		}
		heroesTaken.insert(o.hero);
		if(exclusive)
			tilesTaken.insert(t.tile);
		plan.push_back(o);
	}
	return plan;
}

// sw_CG (v2-exp-CG 4b297e5), lifted verbatim; its tally is pickupPaid_.
void Engine::settlePaid()
{
	// A noted pickup counts once its object is gone from a tile in sight; one
	// still there on a later day was not taken (a fight lost or refused, a
	// dialog declined); a tile out of sight (Cover of Darkness hides objects)
	// waits up to two days.
	CCallback & cb = host_.game();
	std::vector<PendingPaid> keep;
	for(const PendingPaid & p : pendingPaid_)
	{
		if(!cb.isVisible(p.tile))
		{
			if(day_ - p.day < 2)
				keep.push_back(p);
			continue;
		}
		if(!cb.getObj(ObjectInstanceID(p.id), false))
		{
			// Two heroes can walk to one chest while its dialog is open; it is
			// paid once.
			if(paidIds_.insert(p.id).second)
				pickupPaid_ += p.reward;
		}
		else if(day_ == p.day)
			keep.push_back(p);
	}
	pendingPaid_.swap(keep);
}

bool Engine::execute(const std::vector<Option> & plan, const std::vector<Target> & targets, int pass)
{
	CCallback & cb = host_.game();
	if(s_.on("CG"))
		settlePaid();
	// Army joins the main hero before the main hero walks away from it.
	std::vector<Option> order = plan;
	std::stable_sort(order.begin(), order.end(), [&](const Option & a, const Option & b)
	{
		const bool ga = targets[a.target].kind == Target::Kind::Gather;
		const bool gb = targets[b.target].kind == Target::Kind::Gather;
		return ga && !gb;
	});

	bool anyMoved = false;
	for(const Option & o : order)
	{
		const Target & t = targets[o.target];
		const CGHeroInstance * hero = cb.getHero(ObjectInstanceID(o.hero));
		if(!hero || hero->movementPointsRemaining() <= 0)
			continue;
		const auto shared = host_.paths(hero);
		std::vector<int3> steps = host_.routeSteps(shared.get(), hero, t.tile);

		// A hero leaving a job it has not reached, more than two tiles off:
		// why the old one lost (V2M1AA: half the jobs more than a day away were
		// dropped, 80% of them for no other hero).
		{
			const auto lt = lastTile_.find(o.hero);
			if(lt != lastTile_.end() && lt->second != t.tile && lt->second != hero->visitablePos()
				&& (lt->second.z != hero->visitablePos().z || chebyshev(lt->second, hero->visitablePos()) > 2))
			{
				std::string why = "gone";
				for(const Target & old : targets)
					if(old.tile == lt->second && (old.onlyHero < 0 || old.onlyHero == o.hero))
					{
						Option was;
						if(!scoreOne(hero, shared.get(), old, was))
							why = "unscorable (" + std::string(kindName(old.kind)) + ")";
						else
							why = "outscored " + fmt0(was.score) + " < " + fmt0(o.score) + " (" + kindName(old.kind)
								+ " d=" + fmt2(was.days) + ")";
						break;
					}
				host_.logLine("   V2 SWITCH " + hero->getNameTranslated() + " from " + lt->second.toString()
					+ " to " + t.tile.toString() + ": " + why);
			}
		}

		// The job priced its own fight at the destination. Any other guard a
		// step would fight has to pass the same loss budget, or the walk stops
		// short of it.
		const bool pricedEnd = t.kind == Target::Kind::Visit || t.kind == Target::Kind::Monster
			|| t.kind == Target::Kind::EnemyHero || t.kind == Target::Kind::EnemyTown
			|| (t.kind == Target::Kind::Explore && t.id.hasValue());
		for(size_t i = 0; i < steps.size(); ++i)
		{
			const int3 tile = hero->convertToVisitablePos(steps[i]);
			// A step beside unseen ground can walk into a guard nobody could
			// see when the route was planned (the server fights it mid-walk).
			// Stop short: the walk so far shows that ground, and the next pass
			// plans the rest with it in sight.
			if(!surroundingsSeen(tile))
			{
				steps.resize(i);
				break;
			}
			if(pricedEnd && tile == t.tile)
				break;
			// sw_CF (v2-exp-CF): the walk's first step on the hero's own tile (a teleporter) is not a guarded step.
			if(s_.on("CF") && i == 0 && tile == hero->visitablePos())
				continue;
			const CArmedInstance * foe = host_.guardOnStep(tile, hero);
			if(!foe)
				continue;
			const FightEstimate e = host_.estimate(hero, foe);
			if(e.win && e.kept >= 1.0 - s_.lossBudget)
				continue;
			// sw_HD: the guard admitted today for this hero, and only on the job for that gold mine (the Reviewer, October 27th:
			// another job whose path crosses the same guard keeps the budget check).
			if(s_.on("HD") && hdDay_ == day_)
			{
				const auto adm = hdAdmitted_.find({o.hero, foe->id.getNum()});
				if(adm != hdAdmitted_.end() && adm->second == t.tile)
					continue;
			}
			host_.logLine("   V2 STOP " + hero->getNameTranslated() + " short of " + tile.toString()
				+ ": guard " + foe->getObjectName() + " (" + fmt0(double(foe->getArmyStrength()))
				+ ") at step " + std::to_string(i + 1) + " of " + std::to_string(steps.size()));
			stopGuards_.insert({o.hero, tile});
			const bool ownFirst = s_.on("CF") && hero->convertToVisitablePos(steps.front()) == hero->visitablePos();
			steps.resize(i == 1 && ownFirst ? 0 : i);
			break;
		}
		if(steps.empty())
		{
			blocked_.insert({o.hero, t.tile});
			continue;
		}

		const int3 before = hero->visitablePos();
		const int mpBefore = hero->movementPointsRemaining();
		const double armyBefore = armyOf(hero);
		// sw_CG: a one-shot pickup walked to is paid once it is seen gone.
		bool oneShot = false;
		if(s_.on("CG") && t.kind == Target::Kind::Visit)
			if(const CGObjectInstance * tobj = cb.getObj(t.id, false))
				switch(tobj->ID.toEnum())
				{
					case Obj::RESOURCE: case Obj::TREASURE_CHEST: case Obj::CAMPFIRE: case Obj::ARTIFACT:
					case Obj::SPELL_SCROLL: case Obj::PANDORAS_BOX: case Obj::SEA_CHEST: case Obj::FLOTSAM:
						oneShot = true;
						break;
					default:
						break;
				}
		// sw_BS: a gather's success is read on the main hero, not the carrier.
		const CGHeroInstance * gatherTo = t.kind == Target::Kind::Gather ? cb.getHero(t.id) : nullptr;
		const double mainBefore = gatherTo ? armyOf(gatherTo) : 0.0;
		auto mainGained = [&]() -> double
		{
			const CGHeroInstance * m = cb.getHero(t.id);
			return m ? armyOf(m) - mainBefore : 0.0;
		};
		host_.logLine("   V2 p" + std::to_string(pass) + " " + hero->getNameTranslated()
			+ (o.hero == mainHero_ ? "*" : "") + " " + kindName(t.kind) + " " + t.name
			+ " at " + t.tile.toString() + " r=" + fmt0(o.reward) + " loss=" + fmt0(o.loss)
			+ " d=" + fmt2(o.days) + " s=" + fmt0(o.score) + " steps=" + std::to_string(steps.size()));
		// The watcher's pause point and narration before every v2 hero move (the lead, October 23rd: K's PAUSE did nothing because only
		// the legacy loop called it). The reasons feed only under sw_OB; the pause and narration only in a watched game (the host).
		host_.beforeMove(hero, s_.on("OB") ? reasonsJson(o, targets, hero, pass) : std::string());
		hero = cb.getHero(ObjectInstanceID(o.hero));   // a watcher's pause cannot remove a hero, but read it again
		if(!hero)
			continue;
		host_.move(hero, steps);

		hero = cb.getHero(ObjectInstanceID(o.hero));   // a lost fight removes it
		if(hero && s_.on("DL"))
			logDanger(hero, t);
		if(!hero)
		{
			host_.logLine("   V2 LOST hero " + std::to_string(o.hero) + " going to " + t.tile.toString()
				+ " (" + kindName(t.kind) + "), last seen at " + before.toString());
			anyMoved = true;
			++movesToday_;
			continue;
		}
		const bool moved = hero->visitablePos() != before || hero->movementPointsRemaining() < mpBefore;
		if(!moved)
		{
			// A walk the server did not carry out. Logged with what may explain
			// it; after three in a day the hero is left alone until tomorrow
			// (V2M1L map 03: one hero sent 40 walks a day for a week, none taken).
			blocked_.insert({o.hero, t.tile});
			const int n = ++noMoves_[o.hero];
			host_.logLine("   V2 NOMOVE " + hero->getNameTranslated() + " at " + before.toString()
				+ " mp " + std::to_string(mpBefore) + " first step " + hero->convertToVisitablePos(steps.front()).toString()
				+ " queries " + std::to_string(host_.openQueryCount()) + " (" + std::to_string(n) + " today)");
			if(n >= 3)
				doneToday_.insert(o.hero);
			continue;
		}
		anyMoved = true;
		++movesToday_;
		lastTile_[o.hero] = t.tile;
		if(t.kind == Target::Kind::OwnTown && o.score >= 1e10)
			recallTown_ = t.id.getNum();   // a threat recall (see scoreOptions)
		if(hero->visitablePos() == t.tile && t.kind == Target::Kind::Visit)
		{
			visited_[{o.hero, t.tile}] = day_;
			paidSum_ += std::max(0.0, o.reward);
		}
		if(oneShot && hero->visitablePos().z == t.tile.z && chebyshev(hero->visitablePos(), t.tile) <= 1)
			pendingPaid_.push_back({t.id.getNum(), t.tile, std::max(0.0, o.reward), day_});
		if(hero->visitablePos() == t.tile && t.kind == Target::Kind::OwnTown && o.hero != mainHero_ && o.reward > 0.0)
			if(const auto * town = dynamic_cast<const CGTownInstance *>(cb.getObj(t.id, false)))
			{
				host_.logLine("   V2 COURIER " + hero->getNameTranslated() + " takes the garrison of "
					+ town->getNameTranslated() + " (" + fmt0(double(town->getArmyStrength())) + ")");
				host_.takeGarrison(town, hero);
			}

		if(t.kind == Target::Kind::Gather)
		{
			const CGHeroInstance * main = cb.getHero(t.id);
			// The server moves stacks between two heroes only while the exchange
			// a hero opens by stepping onto the other is open (or in one town):
			// CGameHandler::isAllowedExchange. A walk cut short beside the main
			// hero opened nothing, and the old giveArmy here was refused stack
			// by stack; the carrier was then barred for three days. And the army
			// "carried" was read after the walk, when the exchange had already
			// taken it, so a hand-over that worked was often logged as refused.
			// V2M1AG/AU/AW: 299 to 332 of 616 to 701 gathers "refused" in 30 games.
			// Now: what the carrier had before the walk against what it has
			// after; beside the main hero with movement left, it steps onto it;
			// with none left it tries again tomorrow.
			if(main && main->visitablePos().z == hero->visitablePos().z
				&& chebyshev(main->visitablePos(), hero->visitablePos()) <= 1)
			{
				// The walk's last step onto the main hero opens the exchange.
				bool exchanged = hero->convertToVisitablePos(steps.back()) == main->visitablePos();
				const bool bs = s_.on("BS");
				if((bs ? mainGained() < 1.0 : armyOf(hero) > 0.9 * armyBefore) && hero->movementPointsRemaining() > 0)
				{
					host_.move(hero, {hero->convertFromVisitablePos(main->visitablePos())});
					hero = cb.getHero(ObjectInstanceID(o.hero));
					exchanged = true;
				}
				if(hero && (bs ? mainGained() >= 1.0 : armyOf(hero) <= 0.9 * armyBefore))
					host_.logLine("   V2 GATHER " + hero->getNameTranslated() + " handed "
						+ fmt0(bs ? mainGained() : armyBefore - armyOf(hero)) + " of " + fmt0(armyBefore) + " to " + main->getNameTranslated());
				else if(hero && exchanged)
				{
					host_.logLine("   V2 GATHER refused: " + hero->getNameTranslated() + " still carries "
						+ fmt0(armyOf(hero)) + (bs ? " after the exchange, no gather until tomorrow"
							: " after the exchange, no gather for three days"));
					gatherFailed_[o.hero] = day_;
				}
				else if(hero)
					host_.logLine("   V2 GATHER waits: " + hero->getNameTranslated() + " beside "
						+ main->getNameTranslated() + " with no movement left");
			}
		}
	}
	return anyMoved;
}

}
