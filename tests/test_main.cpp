/*
 * test_main.cpp, part of the OmniAI VCMI plugin
 *
 * Standalone unit canaries for the memory and net subsystems. Compiled as a
 * console exe linked against the VCMI import lib; no engine needed.
 * Covers: generational-handle staleness, QSBR deferred reclamation, pending
 * action receipt correlation and rejection rollback.
 */
#include "../StdInc.h"
#include "../memory/GenerationalHandle.h"
#include "../memory/QSBRReclaimer.h"
#include "../net/PendingActionQueue.h"
#include "../eval/ShadowDAG.h"
#include "../eval/UtilityEvaluator.h"
#include "../eval/DifficultyMatrix.h"
#include "../eval/GuardBudget.h"
#include "../eval/LevelReach.h"
#include "../eval/IncomeHold.h"
#include "../memory/LearningStore.h"

#include "networkPacks/PacksForClient.h"
#include "bonuses/CBonusSystemNode.h"
#include "bonuses/Bonus.h"
#include "bonuses/BonusEnum.h"
#include "bonuses/BonusSelector.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>

static int failures = 0;
#define CHECK(cond, name) do { \
		if(cond) { std::printf("PASS %s\n", name); } \
		else { std::printf("FAIL %s\n", name); ++failures; } \
	} while(0)

using namespace omniai;

static void testHandlePackRoundtrip()
{
	GenerationalHandle h(1234, 77);
	GenerationalHandle u = GenerationalHandle::unpack(h.pack());
	CHECK(u == h, "handle pack/unpack roundtrip");
	CHECK(h.valid(), "handle valid when generation != 0");
	CHECK(!GenerationalHandle().valid(), "default handle invalid");
}

static void testStaleGeneration()
{
	HandleRegistry reg;
	auto h1 = reg.acquire(500);
	CHECK(reg.validate(h1), "fresh handle validates");
	CHECK(reg.resolve(h1) == 500, "resolve returns object id");

	reg.retire(500);
	CHECK(!reg.validate(h1), "retired handle fails validation (stale)");
	CHECK(reg.resolve(h1) == -1, "stale resolve returns -1");

	auto h2 = reg.acquire(501);
	CHECK(h2.index == h1.index + 1, "new object gets next slot");
	CHECK(h2.generation == 1, "new slot starts at generation 1");
}

static void testGenerationBumpsOnReuse()
{
	HandleRegistry reg;
	auto h1 = reg.acquire(900);
	reg.retire(900);
	auto h2 = reg.acquire(900); // same object id re-registered (e.g. reload)
	CHECK(h2.index == h1.index, "reacquire reuses the slot");
	CHECK(h2.generation == h1.generation + 1, "generation bumped");
	CHECK(!reg.validate(h1), "old handle still stale after reacquire");
	CHECK(reg.validate(h2), "new handle validates");
}

static void testQSBRDeferredReclaim()
{
	auto & r = QSBRReclaimer::instance();
	r.setParticipants(2);
	r.purge(); // drain leftovers from earlier tests

	auto flag = std::make_shared<int>(1);
	{
		std::weak_ptr<int> w = flag;
		r.retire(flag);
		CHECK(!w.expired(), "limbo keeps object alive after retire");
		CHECK(r.pending() >= 1, "pending counts retired object");
	}

	// One participant quiesces: not enough for a sweep (needs 2)
	r.declareQuiescentState();
	// Second participant quiesces: sweep runs
	r.declareQuiescentState();
	CHECK(r.pending() == 0, "purge runs after all participants quiesce");
}

static void testQSBRDirectPurge()
{
	auto & r = QSBRReclaimer::instance();
	r.retire(std::make_shared<int>(7));
	r.retire(std::make_shared<int>(8));
	size_t before = r.pending();
	r.purge();
	CHECK(before >= 2 && r.pending() == 0, "direct purge drains limbo");
}

static void testReceiptCorrelation()
{
	PendingActionQueue q;
	bool rolled = false;
	q.track(42, 100, ActionKind::Move, [&]{ rolled = true; });
	CHECK(q.pendingCount() == 1, "pending after track");

	PackageApplied applied(PlayerColor(1), 42, 100, true);
	bool matched = q.onReceipt(applied);
	CHECK(matched, "receipt correlates by requestID");
	CHECK(q.pendingCount() == 0, "pending cleared on match");
	CHECK(!rolled, "accepted receipt does not roll back");
}

static void testRejectedActionRollsBack()
{
	PendingActionQueue q;
	bool rolled = false;
	q.track(7, 200, ActionKind::Trade, [&]{ rolled = true; });

	PackageApplied rejected(PlayerColor(1), 7, 200, false);
	bool matched = q.onReceipt(rejected);
	CHECK(matched, "rejected receipt still correlates");
	CHECK(rolled, "rejection runs the rollback");
	CHECK(q.pendingCount() == 0, "pending cleared after rollback");
}

static void testExpirySweep()
{
	PendingActionQueue q;
	bool rolled = false;
	q.track(9, 300, ActionKind::Build, [&]{ rolled = true; });
	// Backdate is not exposed; sweep with zero timeout expires everything.
	size_t swept = q.sweepExpired(std::chrono::milliseconds(0));
	CHECK(swept == 1, "sweepExpired removes stale action");
	CHECK(rolled, "expired action rolls back");
}

static void testShadowDAGSeesSourceBonuses()
{
	// Regression: attach direction was inverted (source attached TO root),
	// which left the shadow root empty and artifactDelta() always zero.
	CBonusSystemNode artifact(BonusNodeType::ARTIFACT, false);
	artifact.addNewBonus(std::make_shared<Bonus>(
		BonusDuration::PERMANENT, BonusType::STACK_HEALTH,
		BonusSource::ARTIFACT, 10, BonusSourceID(ArtifactID(1))));

	ShadowDAG dag;
	const int64_t baseline = dag.valOf(Selector::type()(BonusType::STACK_HEALTH), 0);
	dag.attachSource(artifact);
	const int64_t withArt = dag.valOf(Selector::type()(BonusType::STACK_HEALTH), 0);
	dag.detachSource(artifact);

	CHECK(withArt - baseline == 10, "shadow DAG sees attached source bonuses");
	CHECK(dag.valOf(Selector::type()(BonusType::STACK_HEALTH), 0) == baseline,
		"detach restores baseline");
}

static void testEvaluatorShadowIsLive()
{
	// Regression: shadowOwner_/shadow_ were never assigned, so the DAG path
	// silently returned 0 in production regardless of the attach fix.
	omniai::HandleRegistry reg;
	omniai::UtilityEvaluator eval(reg, omniai::profileFor(1));

	CBonusSystemNode artifact(BonusNodeType::ARTIFACT, false);
	artifact.addNewBonus(std::make_shared<Bonus>(
		BonusDuration::PERMANENT, BonusType::STACK_HEALTH,
		BonusSource::ARTIFACT, 10, BonusSourceID(ArtifactID(1))));

	// bonusNodeDelta goes through the owned ShadowEvaluator - the hero arg
	// is unused in the current implementation, so a null hero is safe here.
	CHECK(eval.bonusNodeDelta(artifact, *static_cast<CGHeroInstance*>(nullptr)) != 0.0,
		"evaluator shadow evaluator is instantiated");
}

static void testLearningStoreDisabledDefaults()
{
	// With the flag off the store must be a pure no-op: every read returns
	// the neutral value and every record is dropped.
	auto & learn = LearningStore::instance();
	learn.init(nullptr); // no flag, no env -> disabled
	CHECK(!learn.enabled(), "learning disabled without flag");
	CHECK(learn.worthAdjust(42) == 0.0, "disabled store zero worth adjust");
	CHECK(learn.dangerThreshold() == 1.1, "disabled store default danger");
	CHECK(!learn.isDepleted(7), "disabled store nothing depleted");
	learn.recordVisit(42, true);
	learn.recordBattle(1.5, false);
	learn.markDepleted(7);
	learn.flush(); // must not write when disabled
	CHECK(learn.worthAdjust(42) == 0.0, "disabled store ignores records");
}

static void testLearningStoreFollowsDir()
{
	// OmniAI.cpp hands the store its omniDir(), which follows OMNIAI_DIR, so
	// an isolated install keeps memory.json beside its decision logs and
	// never writes it to Documents (DMB Dev's DMB-ISOLATION-1 marker).
	namespace fs = std::filesystem;
	const fs::path dir = fs::current_path() / "omniai_test_learning";
	std::error_code ec;
	fs::remove_all(dir, ec);
	_putenv_s("OMNIAI_LEARNING", "1");
	auto & learn = LearningStore::instance();
	learn.setDir(dir.string());
	learn.init(nullptr);
	CHECK(learn.enabled(), "learning on through OMNIAI_LEARNING");
	CHECK(learn.storePath() == (dir / "memory.json").string(), "memory file in the folder set");
	learn.recordVisit(42, true);
	learn.flush();
	CHECK(fs::exists(dir / "memory.json", ec), "flush writes into the folder set");
	// Back to what the other tests expect: learning off, no folder set.
	_putenv_s("OMNIAI_LEARNING", "");
	learn.setDir(std::string());
	learn.init(nullptr);
	CHECK(!learn.enabled(), "learning off once OMNIAI_LEARNING is cleared");
	CHECK(learn.storePath().empty(), "no memory file while learning is off");
	fs::remove_all(dir, ec);
}

static void testIncomeHoldRules()
{
	// sw_IN (eval/IncomeHold.h). A Capitol path from the Fort, about 29,000 gold equivalent for 2,000 a day.
	CHECK(incomePathRepaysFast(29000.0, 2000, 56.0), "IN: Capitol path from the Fort holds on a 56-day horizon");
	CHECK(!incomePathRepaysFast(29000.0, 2000, 28.0), "IN: and not on a 28-day one");
	CHECK(incomePathRepaysFast(17000.0, 2000, 28.0), "IN: from the Castle it holds on 28 days");
	CHECK(incomePathRepaysFast(2500.0, 500, 28.0), "IN: a Town Hall holds everywhere");
	CHECK(!incomePathRepaysFast(5000.0, 0, 112.0), "IN: no income, no hold");
	CHECK(!incomePathRepaysFast(0.0, 1000, 56.0), "IN: a free path holds nothing");
	CHECK(incomeHoldWithin({{10000, true}}, 2500, 2000) == 10000, "IN: 10,000 within 2,500 + 7 x 2,000");
	CHECK(incomeHoldWithin({{10000, true}}, 0, 1000) == 0, "IN: 10,000 out of reach of 7 x 1,000");
	CHECK(incomeHoldWithin({{10000, false}, {2500, true}}, 0, 1000) == 2500, "IN: only fast savings count");
	CHECK(incomeHoldWithin({{8000, true}, {5000, true}, {2000, true}}, 0, 1500) == 10000, "IN: a saving past the reach is skipped, a later one still fits");
	CHECK(incomeHoldWithin({}, 5000, 1000) == 0, "IN: no savings");
}

static void testLevelReachRule()
{
	// sw_XL (eval/LevelReach.h), on V2M1DCFSM15 day 70's shape: the foe underground, the target on the surface, a gate between.
	const std::vector<std::pair<int3, int3>> gates{{int3(136, 138, 1), int3(136, 138, 0)}, {int3(136, 138, 0), int3(136, 138, 1)}};
	CHECK(viaPassages(int3(131, 127, 1), int3(134, 140, 0), gates) == 11 + 2, "XL: foe to gate 11, gate to target 2");
	CHECK(viaPassages(int3(131, 127, 1), int3(134, 140, 1), gates) == 13, "XL: same level is measured directly");
	CHECK(viaPassages(int3(131, 127, 1), int3(134, 140, 0), {}) == INT_MAX, "XL: no known passage, out of reach");
	CHECK(viaPassages(int3(10, 10, 0), int3(12, 12, 1), {{int3(50, 50, 1), int3(50, 50, 0)}}) == INT_MAX,
		"XL: a passage pointing the wrong way does not count");
	const std::vector<std::pair<int3, int3>> two{{int3(40, 40, 0), int3(40, 40, 1)}, {int3(12, 10, 0), int3(90, 90, 1)}};
	CHECK(viaPassages(int3(10, 10, 0), int3(42, 42, 1), two) == 30 + 2, "XL: the shorter crossing wins");
}

static void testIncomeGuardRule()
{
	// sw_HD (eval/GuardBudget.h).
	CHECK(dailyGoldEquivalent(true, false, 1000) == 1000.0, "HD: a gold mine is 1,000 a day");
	CHECK(dailyGoldEquivalent(false, true, 2) == 200.0, "HD: a sawmill is 200 a day");
	CHECK(dailyGoldEquivalent(false, false, 1) == 200.0, "HD: a crystal cavern is 200 a day");
	CHECK(incomeGuardFight(true, 0.60, 1000.0, 32000.0, 20000.0, true), "HD: gold mine, kept 0.60, worth 32,000 against 8,000 lost");
	CHECK(!incomeGuardFight(true, 0.54, 1000.0, 32000.0, 20000.0, true), "HD: not under 0.55");
	CHECK(!incomeGuardFight(false, 0.70, 1000.0, 32000.0, 20000.0, true), "HD: not a loss");
	CHECK(!incomeGuardFight(true, 0.60, 200.0, 32000.0, 20000.0, true), "HD: not for a 200-a-day mine");
	CHECK(!incomeGuardFight(true, 0.60, 1000.0, 15000.0, 20000.0, true), "HD: not when worth under twice the loss (15,000 < 16,000)");
	CHECK(!incomeGuardFight(true, 0.60, 1000.0, 32000.0, 20000.0, false), "HD: not with a seen enemy hero in reach");
	CHECK(!incomeGuardFight(true, 0.60, 1000.0, 32000.0, 0.0, true), "HD: no army, no fight");
}

int main()
{
	testHandlePackRoundtrip();
	testStaleGeneration();
	testGenerationBumpsOnReuse();
	testQSBRDeferredReclaim();
	testQSBRDirectPurge();
	testReceiptCorrelation();
	testRejectedActionRollsBack();
	testExpirySweep();
	testShadowDAGSeesSourceBonuses();
	testEvaluatorShadowIsLive();
	testLearningStoreDisabledDefaults();
	testLearningStoreFollowsDir();
	testIncomeGuardRule();
	testLevelReachRule();
	testIncomeHoldRules();

	std::printf("%s (%d failure%s)\n",
		failures ? "FAILURES" : "ALL PASS", failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
