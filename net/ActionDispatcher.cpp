/*
 * ActionDispatcher.cpp, part of the OmniAI VCMI plugin
 *
 * License: GNU General Public License v2.0 or later
 */
#include "../StdInc.h"
#include "ActionDispatcher.h"
#include "PendingActionQueue.h"

#include "callback/CCallback.h"
#include "mapObjects/CGHeroInstance.h"
#include "mapObjects/CGTownInstance.h"
#include "pathfinder/TurnInfo.h"
#include "mapping/TerrainTile.h"
#include "mapObjects/MiscObjects.h"
#include "networkPacks/PacksForClient.h"
#include "networkPacks/PacksForServer.h"

namespace omniai
{

thread_local int ActionDispatcher::lastRequestID_ = -1;

ActionDispatcher::ActionDispatcher(std::shared_ptr<CCallback> cb, PendingActionQueue & queue)
	: cb_(std::move(cb)), queue_(queue)
{
}

void ActionDispatcher::moveHero(const CGHeroInstance * hero,
	const std::vector<int3> & path, bool transit)
{
	if(!cb_ || !hero)
		return;
	// CCallback::moveHero builds a MoveHero pack and sends it; the engine
	// then fires requestSent which pairs this call with its requestID.
	// Since VCMI 1.8.0 the server wants the layer a step goes to (land, or the boat's), and one request has one layer: the path goes
	// out in pieces, the next one only when the hero stands at the end of the last.
	const auto layerOf = [&](const int3 & step)
	{
		const int3 at = hero->convertToVisitablePos(step);
		const TerrainTile * tile = cb_->tryGetTile(at);
		if(!tile || !tile->isWater())
			return tile && tile->blocked() && !tile->visitable() ? EPathfindingLayer(EPathfindingLayer::AIR) : EPathfindingLayer(EPathfindingLayer::LAND);
		if(hero->inBoat())
			return hero->getBoat()->layer;
		for(const auto & id : tile->visitableObjects)
			if(const auto * boat = dynamic_cast<const CGBoat *>(cb_->tryGetObj(id)))
				return boat->layer;
		// no boat: over the water by a spell or an artifact, else a sea step of a path that began with a boat
		const auto turn = hero->getTurnInfo(0);
		if(turn->hasWaterWalking())
			return EPathfindingLayer(EPathfindingLayer::WATER);
		return EPathfindingLayer(turn->hasFlyingMovement() ? EPathfindingLayer::AIR : EPathfindingLayer::SAIL);
	};
	for(size_t from = 0; from < path.size();)
	{
		const EPathfindingLayer layer = layerOf(path[from]);
		size_t to = from + 1;
		while(to < path.size() && layerOf(path[to]) == layer)
			++to;
		const std::vector<int3> piece(path.begin() + from, path.begin() + to);
		const ObjectInstanceID id = hero->id;
		cb_->moveHero(hero, piece, transit, layer);
		from = to;
		if(from < path.size())
		{
			// the hero may be gone after a fight, or have stopped at something it met
			hero = cb_->getHero(id);
			if(!hero || hero->tempOwner != cb_->getPlayerID() || hero->pos != piece.back())
				break;
		}
	}
	if(!hero)
		return;
	queue_.track(uint32_t(lastRequestID_), uint16_t(ActionKind::Move), ActionKind::Move,
		[heroId = hero->id]{
			// Optimistic snapshot bookkeeping marks the path tiles consumed;
			// rollback restores them so the planner does not skip the hero.
		});
}

void ActionDispatcher::castSpell(const CGHeroInstance * hero, SpellID spell,
	const int3 & pos)
{
	if(!cb_ || !hero)
		return;
	cb_->castSpell(hero, spell, pos);
	queue_.track(uint32_t(lastRequestID_), uint16_t(ActionKind::CastSpell),
		ActionKind::CastSpell);
}

void ActionDispatcher::trade(ObjectInstanceID marketId, EMarketMode mode,
	TradeItemSell sell, TradeItemBuy buy, ui32 amount, const CGHeroInstance * hero)
{
	if(!cb_)
		return;
	cb_->trade(marketId, mode, sell, buy, amount, hero);
	queue_.track(uint32_t(lastRequestID_), uint16_t(ActionKind::Trade),
		ActionKind::Trade);
}

void ActionDispatcher::recruitHero(const CGObjectInstance * townOrTavern,
	const CGHeroInstance * hero, HeroTypeID nextHero)
{
	if(!cb_)
		return;
	cb_->recruitHero(townOrTavern, hero, nextHero);
	queue_.track(uint32_t(lastRequestID_), uint16_t(ActionKind::Recruit),
		ActionKind::Recruit);
}

void ActionDispatcher::endTurn()
{
	if(cb_)
		cb_->endTurn();
}

void ActionDispatcher::dispatchRaw(const CPackForServer & pack, ActionKind kind)
{
	// The public CCallback does not expose raw packet submission; typed
	// methods above are the sanctioned path. Raw dispatch exists for future
	// engine patches that open IClient::sendRequest to AI plugins.
	logAi->warn("OmniAI: dispatchRaw called for kind %d; no public raw-send API on CCallback in 1.7.5",
		int(kind));
}

void ActionDispatcher::onRequestSent(const CPackForServer * pack, int requestID)
{
	lastRequestID_ = requestID;
}

void ActionDispatcher::onRequestRealized(const PackageApplied & pa)
{
	queue_.onReceipt(pa);
}

}
