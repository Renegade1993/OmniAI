/*
 * Vcmi180.h, part of OmniAI
 *
 * License: GNU General Public License v2.0 or later
 */
#pragma once

#include "../StdInc.h"

#include "GameLibrary.h"
#include "callback/CCallback.h"
#include "callback/Calendar.h"
#include "mapObjects/CGHeroInstance.h"
#include "pathfinder/TurnInfo.h"
#include "rewardable/Configuration.h"
#include "rewardable/Interface.h"
#include "texts/CGeneralTextHandler.h"
#include "texts/ITranslator.h"
#include "texts/MetaString.h"

/// VCMI 1.8.0 (S917): calls that were renamed or answer differently, in one place, so that OmniAI reads and weighs what it did on 1.7.5
namespace vcmi180
{
	/// Names of map objects are text identifiers or MetaStrings now; only the log and the learning store read them
	inline std::string textOf(const std::string & text) { return text; }
	inline std::string textOf(const MetaString & text) { return LIBRARY ? text.toString(LIBRARY->staticTexts()) : std::string(); }

	template<typename T>
	std::string nameOf(const T * object)
	{
		if constexpr(requires { object->getNameTranslated(); })
			return object->getNameTranslated();
		else
		{
			// a name the map gave is not in the game's own texts: the identifier then
			const TextIdentifier id(object->getNameTextID());
			return LIBRARY && LIBRARY->generaltexth->identifierExists(id) ? LIBRARY->generaltexth->translateString(id) : object->getNameTextID();
		}
	}
	template<typename T> std::string nameOf(const std::shared_ptr<T> & object) { return nameOf(object.get()); }

	/// ResourceSet::positive of 1.7.5: amounts below 0 count as 0
	inline ResourceSet positive(const ResourceSet & set)
	{
		ResourceSet ret;
		for(const auto & [resource, amount] : set.nonZeroEntries())
			if(amount > 0)
				ret[resource] = amount;
		return ret;
	}

	/// CGHeroInstance::getTotalStrength of 1.7.5: attack, defense and magic times the sum of the creatures' AI values
	inline uint64_t totalStrength(const CGHeroInstance * hero) { return static_cast<uint64_t>(hero->getHeroStrength() * hero->getArmyStrength()); }

	/// CGHeroInstance::movementPointsLimit(onLand) of 1.7.5
	inline int movementLimit(const CGHeroInstance * hero, bool onLand)
	{
		return hero->getTurnInfo(0)->getMaxMovePoints(onLand ? EPathfindingLayer::LAND : EPathfindingLayer::SAIL);
	}

	/// Rewardable::Interface::getAvailableRewards, which the engine library does not export any more
	inline std::vector<ui32> availableRewards(const Rewardable::Interface & object, const CGHeroInstance * hero, Rewardable::EEventType event)
	{
		std::vector<ui32> ret;
		for(size_t i = 0; i < object.configuration.info.size(); ++i)
			if(event == object.configuration.info[i].visitType && (!hero || object.configuration.info[i].limiter.heroAllowed(hero)))
				ret.push_back(static_cast<ui32>(i));
		return ret;
	}

	/// these two throw for a tile in the fog since 1.8.0, and answered with nothing before
	template<typename Callback> std::vector<const CGObjectInstance *> visitableObjects(const Callback & cb, const int3 & tile)
	{
		return cb.isVisible(tile) ? cb.getVisitableObjs(tile) : std::vector<const CGObjectInstance *>();
	}
	template<typename Callback> std::vector<const CGObjectInstance *> guardsOf(const Callback & cb, const int3 & tile)
	{
		return cb.isVisible(tile) ? cb.getGuardingCreatures(tile) : std::vector<const CGObjectInstance *>();
	}
}
