/*
 * engine/Engine.h, part of the OmniAI VCMI plugin
 *
 * License: GNU General Public License v2.0 or later
 *
 * The v2 execution engine (Megaplan-OmniAI-2026-10-04.md, section 4.8). One
 * game day is a loop of passes. Each pass looks at the whole board again,
 * proposes every job any hero could do, scores every hero-job pair in one
 * unit (army value per day of the hero's time, after the army the job is
 * expected to cost), gives each hero its best job that no better pair has
 * taken, and moves every hero as far as today's movement allows. The day ends
 * when a pass moves nobody.
 *
 * The parts are kept apart on purpose: target proposal, scoring, assignment
 * and execution only talk through the Target and Option records below, so
 * any one of them can be replaced without touching the others.
 */
#pragma once

#include "EngineHost.h"
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace omniai::v2
{

/// Tunable numbers. Defaults are the first estimates; the strategy layer
/// (milestone M4) will set them per game.
struct Settings
{
	/// Highest share of a hero's army a voluntary fight may cost.
	double lossBudget = 0.35;
	/// Score multiplier for a hero's previous target, so near-equal jobs do
	/// not swap back and forth between passes.
	double momentum = 1.4;
	/// Days beyond which a job is not considered.
	double horizonDays = 14.0;
	/// Share of a support hero's army that counts as gained when it reaches
	/// the main hero.
	double gatherWorth = 0.6;
	/// Share of a town's garrison that counts as gained when the main hero
	/// collects it.
	double garrisonWorth = 0.8;
	/// The same for a support hero that fetches a garrison to carry it to the
	/// main hero (it still has to walk it over).
	double courierWorth = 0.5;
	/// Army value of a hero kill on top of the army destroyed.
	double heroKillBonus = 2500.0;
	/// Share of the enemy army destroyed that counts as gained.
	double enemyArmyWorth = 0.5;
	/// Experience and primary skills are worth this many times the legacy
	/// price (5 percent of the army per level) to the main hero, and to the
	/// others.
	double xpScaleMain = 1.0;
	double xpScaleSupport = 0.25;
	/// Caps on how much a short resource multiplies a mine's or pile's worth.
	double needCap = 4.0;
	double goldNeedCap = 3.0;
	/// Scores are net value to this power, per day of the hero's time. Below
	/// 1 it favours many near jobs over one far, valuable one (Nullkiller
	/// takes the nearest job that pays at all); 1 ranks by value per day.
	double valueExponent = 0.6;
	/// Share of the value lying just beyond a visit (within `onwardRadius`
	/// tiles of it and further from the hero) added to that visit's worth, so
	/// a hero sweeps a cluster in one direction instead of hopping about it.
	double onwardShare = 0.0;
	int onwardRadius = 6;
	/// A garrison or courier job takes a hero off a job it has not reached
	/// only at this many times that job's score.
	double townSwitchMargin = 2.0;
	/// Passes per day, a bound.
	int maxPasses = 40;
	/// Army lost in a voluntary fight counts this many times its value
	/// against the reward (BK, 1501abe, used 1.5; BI's value is 1.0).
	double lossWeight = 1.0;
	/// BX's explore-density prior (army value per tile over this many tiles),
	/// read only with sw_BX.
	double densityPrior = 30.0;
	double densityPriorTiles = 500.0;
	/// Heroes kept: the first `baseHeroes`, one more per town above the
	/// first, never more than `maxHeroes`.
	int baseHeroes = 3;
	int maxHeroes = 5;
	/// Switches from the parameter file (keys "sw_<name>"): each parked candidate
	/// behind one, so one binary plays every arm. Off unless set, except the six
	/// of the best known configuration (S465: SP, CG, OB, NR, DW, DL), which are
	/// on unless the file sets them to 0.
	std::map<std::string, int> switches;
	bool on(const std::string & name) const
	{
		const auto it = switches.find(name);
		return it != switches.end() && it->second != 0;
	}
};

/// Reads the parameter file at game start (October 12th, plan task 1): a flat
/// JSON object of Settings field names and numbers, and "sw_<name>" switches.
/// A field the file does not name keeps its default (BI's value). `hash` is
/// FNV-1a 64 over every field's effective value and the switches that are on,
/// in a fixed order; `note` says which file, what it changed, what it did not
/// know.
Settings loadSettings(const std::string & path, std::string & hash, std::string & note);

struct Target
{
	enum class Kind { Visit, Monster, OwnTown, Gather, Explore, EnemyHero, EnemyTown };

	Kind kind = Kind::Visit;
	ObjectInstanceID id;   // the object, hero or town; NONE for Explore
	int3 tile;             // where the hero has to arrive
	int32_t onlyHero = -1; // a job only one hero may take (Gather), else -1
	double reward = 0.0;   // hero-independent reward, if any
	std::string name;
};

struct Option
{
	int32_t hero = -1;
	size_t target = 0;
	double reward = 0.0;
	double loss = 0.0;
	double days = 0.0;
	double score = 0.0;
};

/// sw_MH (October 15th): a hero's own fighting worth, without the troops it holds: its level, base attack and
/// defence, and 2 a level of each fighting secondary skill. Nullkiller ranks its main heroes and its hires this way.
double heroWorth(const CGHeroInstance * hero);

class Engine
{
public:
	explicit Engine(IEngineHost & host, Settings settings = Settings());

	/// Plays one day. Called from the shell's turn, after its dawn logging.
	void makeTurn();

	/// Which of the offered secondary skills a hero takes on a level-up, as an
	/// index into `offered`.
	int chooseSecondarySkill(const CGHeroInstance * hero, const std::vector<SecondarySkill> & offered) const;

private:
	IEngineHost & host_;
	Settings s_;

	int day_ = 0;
	int32_t mainHero_ = -1;
	int32_t recallTown_ = -1;                        // the threatened town the main hero was last called to
	std::map<int32_t, int3> lastTile_;              // hero -> tile of its last job (momentum)
	std::set<std::pair<int32_t, int3>> blocked_;     // hero/tile jobs that failed today
	std::set<int32_t> doneToday_;                    // heroes that cannot act again today
	std::map<int32_t, int> noMoves_;                 // walks sent today that moved nothing, per hero
	std::map<std::pair<int32_t, int3>, int> visited_; // hero/tile visits made, by day
	std::map<int32_t, int> gatherFailed_;            // hero -> day its hand-over to the main hero moved nothing
	std::set<std::pair<int32_t, int>> loadedLogged_; // hero/day a carried load first kept the hero out of a fight (sw_CK)
	std::set<std::pair<int32_t, int3>> stopGuards_;  // hero/step tiles a walk stopped short of today (sw_CC)
	double paidSum_ = 0.0;                           // worth of the visits our heroes completed (sw_BX density)
	double pickupPaid_ = 0.0;                        // worth of the one-shot pickups seen gone (sw_CG density)
	struct PendingPaid { int32_t id; int3 tile; double reward; int day; };
	std::vector<PendingPaid> pendingPaid_;           // pickups walked to, not yet seen gone (sw_CG, settlePaid)
	std::set<int32_t> paidIds_;                      // pickups already counted (sw_CG)
	std::map<std::pair<int32_t, int3>, double> clusterCache_;   // (hero, guard) -> clusterValue, for the day (sw_CJ)
	int clusterDay_ = -1;
	std::map<int32_t, double> discovered_;           // object -> its worth to the main hero when first seen
	double discoveredSum_ = 0.0;
	int movesToday_ = 0;
	int xpIdle_ = 0;                                 // sw_XP: 0, 1 (pickup floor 5%) or 2 (loss budget 0.50), today
	bool xpGuard_ = false;                           // sw_XP: a town of ours is threatened today (parts 1-2 off)
	int xpSafe_ = 0;                                 // sw_XP: options scored today with the doubled experience price
	int xpSteps_ = 0;                                // sw_XP: fights scored today under the 0.50 loss budget
	std::vector<FoeInfo> xpFoes_;                    // sw_XP: enemy heroes seen, cached once a pass
	std::set<std::pair<int, int3>> hdLogged_;        // sw_HD: (day, tile) already logged, one V2 HD line each
	std::map<std::pair<int32_t, int32_t>, int3> hdAdmitted_; // sw_HD: (hero, guard) -> the gold mine's tile, day hdDay_
	int hdDay_ = -1;
	std::vector<std::pair<int3, int3>> xlPassages_;  // sw_XL: known level passages, entrance -> exit, once a pass
	std::set<int> monsterLogDay_;
	std::vector<std::vector<uint8_t>> visLevels_;   // tiles seen this pass, per level
	double density_ = 10.0;                          // army value per unseen tile, this pass
	std::map<std::tuple<int, int, int>, std::vector<std::pair<int3, double>>> onward_;   // visits by 8x8 cell, this pass

	// Stages of one pass.
	void hireToCap();
	void pickMainHero();
	std::vector<Target> proposeTargets();
	void proposeExplore(std::vector<Target> & out, double knownValue);
	std::vector<Option> scoreOptions(const std::vector<Target> & targets);
	bool scoreOne(const CGHeroInstance * hero, const CPathsInfo * paths, const Target & t,
		Option & out);
	std::vector<Option> assign(std::vector<Option> options, const std::vector<Target> & targets);
	bool execute(const std::vector<Option> & plan, const std::vector<Target> & targets, int pass);
	std::vector<Option> passOptions_;   // sw_OB: this pass's scored options, for the reasons feed's alternatives
	std::string reasonsJson(const Option & o, const std::vector<Target> & targets, const CGHeroInstance * hero, int pass) const;

	// Helpers.
	double visitValue(const CGObjectInstance * obj, const CGHeroInstance * hero);
	double levelWorth(const CGHeroInstance * hero) const;
	double xpWorth(const CGHeroInstance * hero, double xp);
	double xpScale(const CGHeroInstance * hero) const;
	bool surroundingsSeen(const int3 & tile);
	double gateValue(const CPathsInfo * paths, const int3 & guard);
	double clusterValue(const CPathsInfo * paths, const int3 & guard, const CGHeroInstance * hero,
		const CGObjectInstance * guardObj);
	void settlePaid();
	double onwardValue(const CGHeroInstance * hero, const int3 & tile) const;
	/// sw_DL (log only): the hero's stop tile and every remembered foe near it, with both danger rules' verdicts.
	void logDanger(const CGHeroInstance * hero, const Target & t);
	int dlGatesDay_ = -1;   // sw_DL: the day the GATES line was written
	bool dangerousFor(const CGHeroInstance * hero, const int3 & tile,
		const std::vector<FoeInfo> & foes) const;
	/// sw_EV: dangerousFor with the foe's army scaled by the attack/defence
	/// damage rule against this hero, a 3-day age window and a 0.8 margin.
	bool dangerousEV(const CGHeroInstance * hero, const int3 & tile,
		const std::vector<FoeInfo> & foes) const;
	bool carriesForMain(const CGHeroInstance * hero, const CPathsInfo * paths) const;
	/// sw_XP: the main hero has most of its movement and no job in this pass's plan.
	bool mainIdleIn(const std::vector<Option> & plan) const;
	/// sw_XP: a seen enemy hero (last 3 days) is nearer the tile than the hero is.
	bool xpFoeNearer(const int3 & tile, const CGHeroInstance * hero) const;
	/// sw_XP: no seen enemy hero (last 3 days) that can reach the tile has at least `after` army.
	bool xpStepSafe(const int3 & tile, double after) const;
	static double armyOf(const CGHeroInstance * hero);
	static std::string kindName(Target::Kind kind);
};

}
