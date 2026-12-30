////////////////////////////////////////////////////////////////////////
// Crystal Server - an opensource roleplaying game
////////////////////////////////////////////////////////////////////////
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
////////////////////////////////////////////////////////////////////////

#include "io/ioweeklytasks.hpp"
#include "io/iobountytasks.hpp"

#include "config/configmanager.hpp"
#include "creatures/appearance/mounts/mounts.hpp"
#include "database/database.hpp"
#include "database/databasemanager.hpp"
#include "creatures/monsters/monsters.hpp"
#include "creatures/players/player.hpp"
#include "creatures/players/wheel/player_wheel.hpp"
#include "game/game.hpp"
#include "items/containers/depot/depotchest.hpp"
#include "items/containers/inbox/inbox.hpp"
#include "items/item.hpp"
#include "lib/di/container.hpp"
#include "lua/scripts/lua_environment.hpp"
#include "utils/tools.hpp"

constexpr uint32_t WEEK_SECONDS = 7 * 24 * 60 * 60;
constexpr const char* WEEKLY_TASKS_LAST_RESET_CONFIG = "weekly_tasks_last_reset_timestamp";
// JustRL rate: the Weekly Tasks Hunting Task Points and Soulseals are multiplied by this (official = 1)
constexpr uint32_t WEEKLY_TASKS_REWARD_RATE = 2;

IOWeeklyTasks &IOWeeklyTasks::getInstance() {
	return inject<IOWeeklyTasks>();
}

void IOWeeklyTasks::checkWeeklyRewardsOnLogin(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	// Check if this player was flagged for reward distribution during server save
	// The flag is set by markAllPlayersForRewardDistribution() in the SS globalevent on reset day
	if (weeklyData.needsRewardDistribution) {
		// Attempt distribution FIRST, and only clear the flag afterwards. Clearing the
		// flag before confirming the distribution path actually ran could permanently
		// strand a reward if the gate below short-circuited (e.g. rewardHuntingTasksPoints
		// was stale/0 in memory even though completed tasks exist).
		//
		// Gate on the completed-task counts (the true source of truth), NOT on
		// rewardHuntingTasksPoints which can be 0 in memory at this moment.
		// distributeWeeklyRewards() is self-guarding: it returns early when
		// totalCompleted == 0, so calling it unconditionally here is safe and correct,
		// and it recomputes the HTP from the completed counts regardless of wpf.
		const bool hadCompletedTasks = (weeklyData.completedKillTasks + weeklyData.completedDeliveryTasks) > 0;
		if (hadCompletedTasks) {
			distributeWeeklyRewards(player);
		}

		weeklyData.needsRewardDistribution = false;

		// Always reset so they see the new-week difficulty selector.
		resetWeeklyTaskData(player);
	}
}

void IOWeeklyTasks::initializeWeeklyTasks(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	// If no tasks exist, the player hasn't selected a difficulty yet
	// (first time or after a reset). Set weeklyProgressFinished = 1 so the client
	// shows the weekly progress / difficulty selection screen.
	if (weeklyData.killTasks.empty()) {
		weeklyData.weeklyProgressFinished = 1;
		return;
	}

	// Check if flagged for reward distribution (same logic as login check)
	if (weeklyData.needsRewardDistribution) {
		const bool hadCompletedTasks = (weeklyData.completedKillTasks + weeklyData.completedDeliveryTasks) > 0;
		if (hadCompletedTasks) {
			distributeWeeklyRewards(player);
		}
		weeklyData.needsRewardDistribution = false;
		resetWeeklyTaskData(player);
	}
}

void IOWeeklyTasks::generateWeeklyTasks(const std::shared_ptr<Player> &player, uint8_t difficulty) {
	if (!player) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	bool hasExpansion = player->hasWeeklyTaskExpansion();
	uint8_t maxKillTasks = hasExpansion ? WEEKLY_KILL_TASKS_EXPANSION : WEEKLY_KILL_TASKS_NORMAL;
	uint8_t maxDeliveryTasks = hasExpansion ? WEEKLY_DELIVERY_TASKS_EXPANSION : WEEKLY_DELIVERY_TASKS_NORMAL;

	const auto &bestiaryList = g_game().getBestiaryList();
	if (bestiaryList.size() < 36) {
		g_logger().warn("[IOWeeklyTasks::generateWeeklyTasks] - Bestiary list too small ({}), cannot generate tasks", bestiaryList.size());
		return;
	}

	// Only clear and reset fields after confirming we can actually generate.
	weeklyData.killTasks.clear();
	weeklyData.deliveryTasks.clear();
	weeklyData.weeklyDifficulty = difficulty;
	weeklyData.difficultyMultiplier = std::min(difficulty, static_cast<uint8_t>(DIFFICULTY_MULTIPLIER_MASTER));
	weeklyData.completedKillTasks = 0;
	weeklyData.completedDeliveryTasks = 0;
	weeklyData.weeklyProgressFinished = 0;
	weeklyData.rewardHuntingTasksPoints = 0;
	weeklyData.rewardSoulseals = 0;
	weeklyData.killTaskRewardExp = 0;
	weeklyData.deliveryTaskRewardExp = 0;

	// Generate kill tasks
	std::vector<uint16_t> blackList;
	auto maxIndex = static_cast<int32_t>(bestiaryList.size() - 1);

	// "Any creature" task - fixed kill counts per difficulty
	// Beginner=1000, Adept=2000, Expert=3000, Master=4000
	weeklyData.anyCreatureTotalKills = getAnyCreatureKillCount(difficulty);
	weeklyData.anyCreatureCurrentKills = 0;

	uint8_t killTasksGenerated = 0;
	uint8_t tries = 0;
	while (killTasksGenerated < maxKillTasks && tries < 200) {
		uint16_t raceId = (*(std::next(bestiaryList.begin(), uniform_random(0, maxIndex)))).first;
		tries++;

		if (std::count(blackList.begin(), blackList.end(), raceId) != 0) {
			continue;
		}

		blackList.push_back(raceId);
		const auto mtype = g_monsters().getMonsterTypeByRaceId(raceId);
		if (!mtype || mtype->isBoss() || mtype->info.experience == 0 || !mtype->info.isPreyable || mtype->info.isPreyExclusive) {
			continue;
		}

		// Filter by bestiary difficulty based on chosen weekly difficulty
		// Beginner: Easy creatures (stars 0-1)
		// Adept: Easy + Medium creatures (stars 0-3)
		// Expert: Medium + Hard creatures (stars 2-5)
		// Master: Hard + Challenging creatures (stars 4-6)
		bool validForDifficulty = false;
		switch (difficulty) {
			case 0: // Beginner
				validForDifficulty = (mtype->info.bestiaryStars <= 1);
				break;
			case 1: // Adept
				validForDifficulty = (mtype->info.bestiaryStars <= 3);
				break;
			case 2: // Expert
				validForDifficulty = (mtype->info.bestiaryStars >= 3 && mtype->info.bestiaryStars <= 4);
				break;
			case 3: // Master
				validForDifficulty = (mtype->info.bestiaryStars >= 4);
				break;
		}

		if (!validForDifficulty) {
			continue;
		}

		WeeklyKillTask task;
		task.raceId = raceId;
		task.totalKills = getTaskKillCount(player->getLevel(), difficulty);
		task.currentKills = 0;
		weeklyData.killTasks.push_back(task);
		killTasksGenerated++;
	}

	// Generate delivery tasks from Lua-loaded delivery items list
	// Source: data/scripts/lib/task_board_delivery_items.lua
	if (deliveryItems.empty()) {
		g_logger().warn("[IOWeeklyTasks::generateWeeklyTasks] - No delivery items loaded from Lua");
	}

	uint8_t deliveryTasksGenerated = 0;
	std::vector<uint16_t> usedItemIds;
	auto maxAvailableDelivery = std::min(static_cast<size_t>(maxDeliveryTasks), deliveryItems.size());
	while (deliveryTasksGenerated < maxAvailableDelivery) {
		uint16_t randomIndex = uniform_random(0, static_cast<int32_t>(deliveryItems.size() - 1));
		const auto &deliveryItem = deliveryItems[randomIndex];

		if (std::count(usedItemIds.begin(), usedItemIds.end(), deliveryItem.itemId) != 0) {
			continue;
		}
		usedItemIds.push_back(deliveryItem.itemId);

		WeeklyDeliveryTask task;
		task.index = deliveryTasksGenerated;
		task.itemId = deliveryItem.itemId;
		task.totalItems = rollDeliveryCount(deliveryItem);
		task.collectedItems = 0;
		weeklyData.deliveryTasks.push_back(task);
		deliveryTasksGenerated++;
	}

	// Set reward experience (~1995 * level, same for kill and delivery, capped by difficulty)
	weeklyData.killTaskRewardExp = calculateRewardExp(player->getLevel(), difficulty);
	weeklyData.deliveryTaskRewardExp = calculateRewardExp(player->getLevel(), difficulty);

	// Initialize reward values (0 completed tasks = 0 HTP, 0 soulseals)
	weeklyData.rewardHuntingTasksPoints = 0;
	weeklyData.rewardSoulseals = 0;
}

void IOWeeklyTasks::onCreatureKill(const std::shared_ptr<Player> &player, uint16_t raceId) {
	if (!player) {
		return;
	}

	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();
	bool updated = false;

	uint32_t kills = 2;

	// Update "any creature" counter
	const auto mtype = g_monsters().getMonsterTypeByRaceId(raceId);
	const auto &bestiaryList = g_game().getBestiaryList();

	bool validBestiaryCreature = mtype
		&& mtype->info.experience > 0
		&& mtype->info.isPreyable
		&& !mtype->info.isPreyExclusive
		&& bestiaryList.find(raceId) != bestiaryList.end();

	if (validBestiaryCreature) {
		if (weeklyData.anyCreatureCurrentKills < weeklyData.anyCreatureTotalKills) {
			weeklyData.anyCreatureCurrentKills += kills;
			updated = true;

			if (weeklyData.anyCreatureCurrentKills >= weeklyData.anyCreatureTotalKills) {
				weeklyData.completedKillTasks++;
				player->addExperience(nullptr, weeklyData.killTaskRewardExp, false);
				player->sendTextMessage(MESSAGE_STATUS, "You have completed the weekly 'any creature' kill task!");
				player->sendBannerType(BANNER_TYPE_WEEKLY_TASK_ANY_CREATURE);
				recalculateWeeklyRewardValues(player);
			}
		}
	}

	// Update specific creature tasks
	for (auto &task : weeklyData.killTasks) {
		if (task.raceId == raceId && task.currentKills < task.totalKills) {
			task.currentKills = std::min<uint16_t>(task.currentKills + kills, task.totalKills);
			updated = true;
			if (task.currentKills >= task.totalKills) {
				weeklyData.completedKillTasks++;

				// Grant exp immediately per completed task (real Tibia behavior)
				player->addExperience(nullptr, weeklyData.killTaskRewardExp, false);

				player->sendTextMessage(MESSAGE_STATUS, "You have completed a weekly kill task!");
				player->sendScreenshotAndBannerWeeklyTaskSpecificFinished(task.raceId);
				recalculateWeeklyRewardValues(player);
				player->refreshTaskIcons();
			}
			break;
		}
	}

	if (updated) {
		player->sendWeeklyTaskData();
	}
}

void IOWeeklyTasks::deliverWeeklyTask(const std::shared_ptr<Player> &player, uint8_t taskIndex) {
	if (!player) {
		return;
	}

	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	if (taskIndex >= weeklyData.deliveryTasks.size()) {
		return;
	}

	auto &task = weeklyData.deliveryTasks[taskIndex];

	// Already delivered
	if (task.delivered != 0) {
		return;
	}

	uint16_t itemId = task.itemId;
	uint32_t required = task.totalItems;

	// Count available items from inventory, stash, and depot (excluding inbox)
	uint32_t inventoryCount = player->getItemTypeCount(itemId, -1);
	uint32_t stashCount = player->getStashItemCount(itemId);
	uint32_t depotCount = getDepotItemCount(player, itemId);
	uint32_t totalAvailable = inventoryCount + stashCount + depotCount;

	if (totalAvailable < required) {
		return;
	}

	// Remove items: inventory first, then stash, then depot
	uint32_t leftToRemove = required;

	if (leftToRemove > 0 && inventoryCount > 0) {
		uint32_t removeFromInventory = std::min(inventoryCount, leftToRemove);
		if (player->removeItemOfType(itemId, removeFromInventory, -1, false)) {
			leftToRemove -= removeFromInventory;
		}
	}

	if (leftToRemove > 0 && stashCount > 0) {
		uint32_t removeFromStash = std::min(stashCount, leftToRemove);
		if (player->withdrawItem(itemId, removeFromStash)) {
			leftToRemove -= removeFromStash;
		}
	}

	if (leftToRemove > 0 && depotCount > 0) {
		uint32_t removedFromDepot = removeDepotItems(player, itemId, leftToRemove);
		leftToRemove -= removedFromDepot;
	}

	if (leftToRemove > 0) {
		// Failed to remove all items, shouldn't happen
		return;
	}

	task.collectedItems = task.totalItems;
	task.delivered = 1;
	weeklyData.completedDeliveryTasks++;

	player->addExperience(nullptr, weeklyData.deliveryTaskRewardExp, true);
	player->sendTextMessage(MESSAGE_STATUS, "You have completed a weekly delivery task!");
	recalculateWeeklyRewardValues(player);

	// Update client
	player->sendWeeklyTaskData();
}

uint32_t IOWeeklyTasks::getDepotItemCount(const std::shared_ptr<Player> &player, uint16_t itemId) {
	uint32_t count = 0;
	const auto &depotItems = player->getDepotChestItemsId();
	const auto it = depotItems.find(itemId);
	if (it != depotItems.end()) {
		for (const auto &[tier, tierCount] : it->second) {
			count += tierCount;
		}
	}
	return count;
}

uint32_t IOWeeklyTasks::removeDepotItems(const std::shared_ptr<Player> &player, uint16_t itemId, uint32_t amount) {
	uint32_t removed = 0;

	// Iterate all depot chests (0-20)
	for (uint32_t depotId = 0; depotId <= 20; ++depotId) {
		if (removed >= amount) {
			break;
		}

		auto depotChest = player->getDepotChest(depotId, false);
		if (!depotChest) {
			continue;
		}

		const auto &container = depotChest->getContainer();
		if (!container) {
			continue;
		}

		std::vector<std::shared_ptr<Item>> itemsToRemove;
		for (ContainerIterator it = container->iterator(); it.hasNext(); it.advance()) {
			const auto &item = *it;
			if (item && item->getID() == itemId) {
				itemsToRemove.push_back(item);
			}
		}

		for (const auto &item : itemsToRemove) {
			if (removed >= amount) {
				break;
			}

			uint32_t itemCount = Item::countByType(item, -1);
			uint32_t toRemove = std::min(itemCount, amount - removed);

			if (toRemove >= itemCount) {
				g_game().internalRemoveItem(item);
				removed += itemCount;
			} else {
				g_game().internalRemoveItem(item, toRemove);
				removed += toRemove;
			}
		}
	}

	return removed;
}

bool IOWeeklyTasks::shouldResetWeekly() const {
	auto now = std::chrono::system_clock::now();
	auto time_t_now = std::chrono::system_clock::to_time_t(now);
	std::tm tm_buf {};
#ifdef _WIN32
	gmtime_s(&tm_buf, &time_t_now);
#else
	gmtime_r(&time_t_now, &tm_buf);
#endif
	std::tm* tm_now = &tm_buf;

	// Reset on configured day during server save window
	int resetDay = parseDayOfWeek(g_configManager().getString(WEEKLY_TASKS_RESET_DAY));
	return tm_now->tm_wday == resetDay && tm_now->tm_hour < 1;
}

void IOWeeklyTasks::performWeeklyReset(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	// Distribute pending rewards (soulseals + HTP at Monday server save)
	distributeWeeklyRewards(player);

	// Reset to empty state - player must choose difficulty again
	resetWeeklyTaskData(player);
}

void IOWeeklyTasks::resetWeeklyTaskData(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	// Mark as finished but keep old task data visible so the client shows
	// the "finished" screen with the previous week's results.
	// Tasks will be cleared when generateWeeklyTasks() is called after
	// the client sends the new difficulty selection byte.
	auto &weeklyData = player->getWeeklyTaskData();
	weeklyData.weeklyProgressFinished = 1;
}

uint32_t IOWeeklyTasks::getHTPPerKillTask(uint8_t difficulty) {
	// HTP awarded per completed kill task, based on difficulty
	// Beginner: 25, Adept: 50, Expert: 100, Master: 110
	switch (difficulty) {
		case 0:
			return 25;
		case 1:
			return 50;
		case 2:
			return 100;
		case 3:
			return 110;
		default:
			return 25;
	}
}

uint8_t IOWeeklyTasks::getHTPMultiplier(uint8_t completedTasks) {
	// Real Tibia HTP multiplier based on total completed tasks in the week
	// Weekly Progress milestones: 0-4(x1), 5-8(x2), 9-12(x3), 13-16(x4), 17-18(x8)
	// Max possible tasks: 18 (9 kill + 9 delivery with expansion)
	if (completedTasks >= 17) {
		return 8;
	}
	if (completedTasks >= 13) {
		return 5;
	}
	if (completedTasks >= 9) {
		return 3;
	}
	if (completedTasks >= 5) {
		return 2;
	}
	return 1;
}

void IOWeeklyTasks::distributeWeeklyRewards(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();
	uint8_t totalCompleted = weeklyData.completedKillTasks + weeklyData.completedDeliveryTasks;

	if (totalCompleted == 0) {
		return;
	}

	// Calculate HTP reward:
	// Kill task HTP depends on difficulty: Beginner=25, Adept=50, Expert=100, Master=110
	// Delivery task = 75 HTP each
	// Then apply reward multiplier based on total completed
	uint32_t htpPerKillTask = getHTPPerKillTask(weeklyData.weeklyDifficulty);
	uint32_t baseHTP = (weeklyData.completedKillTasks * htpPerKillTask) + (weeklyData.completedDeliveryTasks * 75);
	uint8_t multiplier = getHTPMultiplier(totalCompleted);
	uint32_t totalHTP = baseHTP * multiplier * WEEKLY_TASKS_REWARD_RATE;

	// Soulseals: 1 per completed task (no milestone multiplier), times the JustRL reward rate
	uint32_t soulseals = totalCompleted * WEEKLY_TASKS_REWARD_RATE;

	// Grant hunting task points
	if (totalHTP > 0) {
		player->addTaskHuntingPoints(totalHTP);
	}

	// Grant soulseals to the player
	if (soulseals > 0) {
		player->addSoulsealsPoints(soulseals);
	}

	// Notify the player about received rewards
	player->sendTextMessage(MESSAGE_EVENT_ADVANCE, fmt::format("[Weekly Tasks] Week ended! You completed {} tasks.\n  Hunting Task Points: +{}\n  Soulseals: +{}", totalCompleted, totalHTP, soulseals));

	// Update resource balance on the client
	player->sendTaskBoardResourceBalance();
}

void IOWeeklyTasks::claimWeeklyRewards(const std::shared_ptr<Player> &player) {
	distributeWeeklyRewards(player);
}

const std::vector<HuntingTaskShopOffer> &IOWeeklyTasks::getShopOffers() const {
	return shopOffers;
}

void IOWeeklyTasks::buyShopOffer(const std::shared_ptr<Player> &player, uint8_t offerIndex) {
	if (!player || offerIndex >= shopOffers.size()) {
		g_logger().warn("[IOWeeklyTasks::buyShopOffer] - Invalid: player={}, offerIndex={}, shopSize={}", player ? player->getName() : "null", offerIndex, shopOffers.size());
		return;
	}

	const auto &offer = shopOffers[offerIndex];
	if (isEliteShopOffer(offer)) {
		buyEliteShopOffer(player, offer);
		return;
	}
	g_logger().debug("[IOWeeklyTasks::buyShopOffer] - Player {} buying offer #{}: '{}' (type={}, itemId={}, price={})", player->getName(), offerIndex, offer.name, static_cast<int>(offer.offerType), offer.looktypeOrItemId, offer.price);

	// For Bonus Promotion, price is progressive: cost(n) = 100 + 50 * n * (n - 1)
	// where n = next point number (alreadyPurchased + 1)
	uint32_t actualPrice = offer.price;
	if (offer.offerType == HUNTING_SHOP_OFFER_BONUS_PROMOTION) {
		uint16_t alreadyPurchased = player->wheel()->getExtraPointsFromHuntingTaskShop();
		if (alreadyPurchased >= 50) {
			player->sendMessageDialog("You have already purchased the maximum number of promotion points.");
			player->sendHuntingTaskShopData();
			return;
		}
		uint32_t n = alreadyPurchased + 1;
		actualPrice = 100 + 50 * n * (n - 1);
	}

	uint64_t points = player->getTaskHuntingPoints();
	if (points < actualPrice) {
		player->sendMessageDialog("You don't have enough Hunting Task Points to purchase this offer.");
		player->sendHuntingTaskShopData();
		return;
	}

	// Check if already purchased (one-time purchases)
	if (offer.offerType == HUNTING_SHOP_OFFER_WEEKLY_EXPANSION && player->hasWeeklyTaskExpansion()) {
		player->sendMessageDialog("You already have the Permanent Weekly Task Expansion.");
		player->sendHuntingTaskShopData();
		return;
	}

	if (offer.offerType == HUNTING_SHOP_OFFER_MOUNT) {
		auto mount = g_game().mounts->getMountByClientID(static_cast<uint16_t>(offer.looktypeOrItemId));
		if (mount && player->hasMount(mount)) {
			player->sendMessageDialog("You already have this mount.");
			player->sendHuntingTaskShopData();
			return;
		}
	}

	if (offer.offerType == HUNTING_SHOP_OFFER_OUTFIT) {
		if (player->canWearOutfit(static_cast<uint16_t>(offer.looktypeOrItemId), offer.addon)) {
			player->sendMessageDialog("You already have this outfit.");
			player->sendHuntingTaskShopData();
			return;
		}
	}

	player->useTaskHuntingPoints(actualPrice);

	// Helper: create an item suitable for the store inbox (decoration kit if not pickupable)
	auto createItemForInbox = [](uint16_t itemId, uint16_t itemCount) -> std::shared_ptr<Item> {
		// First try with createWrappableItem=true (handles wrapable items automatically)
		auto item = Item::CreateItem(itemId, itemCount, nullptr, true);
		if (!item) {
			return nullptr;
		}
		// If the item is already pickupable, it's fine for the inbox
		if (item->isPickupable()) {
			return item;
		}
		// Not pickupable (e.g. bed parts) — create a decoration kit manually
		const ItemType &it = Item::items[itemId];
		auto kit = std::make_shared<Item>(ITEM_DECORATION_KIT, 1);
		kit->setCustomAttribute("unWrapId", static_cast<int64_t>(itemId));
		kit->setAttribute(ItemAttribute_t::DESCRIPTION, "Unwrap it in your own house to create a <" + it.name + ">.");
		return kit;
	};

	// Helper: deliver `total` units of `itemId` into the given container. A stackable item
	// is split across stacks of at most its stack size; a non-stackable one (the golden raid
	// token among them) is delivered as `total` separate items, because handing a count to
	// Item::CreateItem would set CHARGES on it rather than a quantity.
	auto deliverUnits = [&createItemForInbox, &player](const std::shared_ptr<Container> &container, uint16_t itemId, uint16_t total) -> bool {
		const ItemType &itemType = Item::items[itemId];
		uint16_t perStack = 1;
		if (itemType.stackable && itemType.stackSize > 0) {
			perStack = itemType.stackSize;
		}

		uint32_t remaining = std::max<uint16_t>(1, total);
		while (remaining > 0) {
			const auto chunk = static_cast<uint16_t>(std::min<uint32_t>(remaining, perStack));
			const auto &item = createItemForInbox(itemId, chunk);
			if (!item) {
				g_logger().warn("[IOWeeklyTasks::buyShopOffer] - Failed to create item with id {}", itemId);
				return false;
			}

			uint32_t remainderCount = 0;
			const auto ret = g_game().internalAddItem(std::static_pointer_cast<Cylinder>(container), item, INDEX_WHEREEVER, FLAG_NOLIMIT, false, remainderCount);
			if (ret != RETURNVALUE_NOERROR) {
				g_logger().warn("[IOWeeklyTasks::buyShopOffer] - Failed to add item {} to store inbox of {}: {}", itemId, player->getName(), static_cast<int>(ret));
				return false;
			}

			remaining -= chunk;
		}
		return true;
	};

	switch (offer.offerType) {
		case HUNTING_SHOP_OFFER_ITEM: {
			// Deliver to the STORE inbox, which is where the confirmation message below tells
			// the player to look. getInbox() is the ordinary inbox (player_inboxitems, "Your
			// Inbox" inside the depot locker) -- a different container entirely, so every
			// purchase silently landed somewhere the player was never pointed at.
			const auto &storeInbox = player->getStoreInbox();
			if (!storeInbox) {
				g_logger().warn("[IOWeeklyTasks::buyShopOffer] - Player {} has no store inbox", player->getName());
				player->sendMessageDialog("Your store inbox is not available. Please relog and try again.");
				break;
			}
			if (!deliverUnits(storeInbox, static_cast<uint16_t>(offer.looktypeOrItemId), offer.count)) {
				player->sendMessageDialog("Failed to deliver item to your store inbox. Please contact an administrator.");
				break;
			}
			player->sendTextMessage(MESSAGE_STATUS, "You have purchased: " + offer.name + ". Check your Store inbox.");
			break;
		}
		case HUNTING_SHOP_OFFER_ITEM_DOUBLE: {
			// Two-part furniture (beds). The offer carries BOTH ids and the client draws both
			// sprites, so both parts have to be delivered. Nothing in the engine materialises a
			// bed's partner on unwrap: the "unWrapId" custom attribute holds exactly one item id
			// (set the same way in Game::createItemBatch and Game::addItemStoreInbox), and
			// BedItem::getNextBedItem() only LOOKS UP an already existing bed item on the
			// neighbouring tile. Sending one kit therefore gave the player half a bed.
			const auto &storeInbox = player->getStoreInbox();
			if (!storeInbox) {
				g_logger().warn("[IOWeeklyTasks::buyShopOffer] - Player {} has no store inbox", player->getName());
				player->sendMessageDialog("Your store inbox is not available. Please relog and try again.");
				break;
			}

			std::vector<uint16_t> partIds { static_cast<uint16_t>(offer.looktypeOrItemId) };
			if (offer.itemId2 != 0) {
				partIds.emplace_back(static_cast<uint16_t>(offer.itemId2));
			}

			bool deliveredAllParts = true;
			for (const auto partId : partIds) {
				if (!deliverUnits(storeInbox, partId, offer.count)) {
					deliveredAllParts = false;
				}
			}

			if (!deliveredAllParts) {
				player->sendMessageDialog("Part of this offer could not be delivered to your store inbox. Please contact an administrator.");
				break;
			}

			player->sendTextMessage(MESSAGE_STATUS, "You have purchased: " + offer.name + ". Check your Store inbox.");
			break;
		}
		case HUNTING_SHOP_OFFER_MOUNT: {
			// Unlock mount for the player
			auto mount = g_game().mounts->getMountByClientID(static_cast<uint16_t>(offer.looktypeOrItemId));
			if (mount) {
				player->tameMount(mount->id);
			}
			player->sendTextMessage(MESSAGE_STATUS, "You have unlocked the mount: " + offer.name);
			break;
		}
		case HUNTING_SHOP_OFFER_OUTFIT: {
			// Unlock outfit/addon for the player
			player->addOutfit(static_cast<uint16_t>(offer.looktypeOrItemId), offer.addon);
			player->sendTextMessage(MESSAGE_STATUS, "You have unlocked the outfit: " + offer.name);
			break;
		}
		case HUNTING_SHOP_OFFER_BONUS_PROMOTION: {
			player->wheel()->addExtraPointsFromHuntingTaskShop(1);
			// Persist the purchased promotion point to KV immediately. Without this the
			// new value lives only in memory until the next full savePlayer, so a crash,
			// disconnect, or a save firing on another (partially-loaded) Player instance
			// before then would silently lose the purchase. (Ref: upstream PR #757.)
			player->wheel()->saveKVHuntingTaskShopExtraPoints();
			player->sendTextMessage(MESSAGE_STATUS, "You have purchased an extra Wheel of Destiny promotion point.");
			player->wheel()->sendOpenWheelWindow(player->getID());
			break;
		}
		case HUNTING_SHOP_OFFER_WEEKLY_EXPANSION: {
			player->setWeeklyTaskExpansion(true);
			// Write immediately to DB so a crash/disconnect before the next savePlayer
			// cannot roll back the purchase.
			Database &expansionDb = Database::getInstance();
			expansionDb.executeQuery(
				"UPDATE `player_weekly_tasks` SET `has_expansion` = 1 WHERE `player_id` = " + std::to_string(player->getGUID())
			);
			player->sendTextMessage(MESSAGE_STATUS, "You have purchased the Permanent Weekly Task Expansion! Your weekly tasks will now have 9 slots instead of 6.");
			break;
		}
		default:
			break;
	}

	player->sendHuntingTaskShopData();
}

void IOWeeklyTasks::initializeShopOffers() {
	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	shopOffers.clear();

	lua_State* L = g_luaEnvironment().getLuaState();
	if (!L) {
		g_logger().warn("[IOWeeklyTasks::initializeShopOffers] - Lua state not available");
		return;
	}

	lua_getglobal(L, "HUNT_TASK_SHOP_OFFERS");
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		g_logger().warn("[IOWeeklyTasks::initializeShopOffers] - HUNT_TASK_SHOP_OFFERS table not found in Lua, "
		                "check data/scripts/lib/task_board_shop.lua");
		return;
	}

	lua_pushnil(L);
	while (lua_next(L, -2) != 0) {
		if (lua_istable(L, -1)) {
			HuntingTaskShopOffer offer;

			lua_getfield(L, -1, "offerType");
			offer.offerType = static_cast<HuntingTaskShopOfferType_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			lua_getfield(L, -1, "name");
			if (lua_isstring(L, -1)) {
				offer.name = lua_tostring(L, -1);
			}
			lua_pop(L, 1);

			lua_getfield(L, -1, "description");
			if (lua_isstring(L, -1)) {
				offer.description = lua_tostring(L, -1);
			}
			lua_pop(L, 1);

			lua_getfield(L, -1, "looktypeOrItemId");
			offer.looktypeOrItemId = static_cast<uint32_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			lua_getfield(L, -1, "addon");
			if (lua_isnumber(L, -1)) {
				offer.addon = static_cast<uint8_t>(lua_tointeger(L, -1));
			}
			lua_pop(L, 1);

			lua_getfield(L, -1, "itemId2");
			if (lua_isnumber(L, -1)) {
				offer.itemId2 = static_cast<uint32_t>(lua_tointeger(L, -1));
			}
			lua_pop(L, 1);

			lua_getfield(L, -1, "price");
			offer.price = static_cast<uint32_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			// Units delivered per purchase. This field was not read at all, so an offer
			// written as `count = 10` was accepted silently and then handed over 1 item.
			lua_getfield(L, -1, "count");
			if (lua_isnumber(L, -1)) {
				offer.count = static_cast<uint16_t>(std::clamp<int64_t>(lua_tointeger(L, -1), 1, std::numeric_limits<uint16_t>::max()));
			}
			lua_pop(L, 1);

			// Validate mount looktype
			if (offer.offerType == HUNTING_SHOP_OFFER_MOUNT) {
				auto mount = g_game().mounts->getMountByClientID(static_cast<uint16_t>(offer.looktypeOrItemId));
				if (!mount) {
					g_logger().warn("[IOWeeklyTasks::initializeShopOffers] - Mount offer '{}' has invalid clientId {}, skipping", offer.name, offer.looktypeOrItemId);
					lua_pop(L, 1);
					continue;
				}
			}

			// Validate outfit looktype
			if (offer.offerType == HUNTING_SHOP_OFFER_OUTFIT) {
				if (!g_game().isLookTypeRegistered(static_cast<uint16_t>(offer.looktypeOrItemId))) {
					g_logger().warn("[IOWeeklyTasks::initializeShopOffers] - Outfit offer '{}' has unregistered looktype {}, skipping", offer.name, offer.looktypeOrItemId);
					lua_pop(L, 1);
					continue;
				}
			}

			shopOffers.push_back(offer);
		}
		lua_pop(L, 1);
	}

	lua_pop(L, 1);

	g_logger().info("Loaded {} weekly task shop offers from Lua", shopOffers.size());

	// Winter Update 2026: the Elite Bounty Points offers go last, so the positions of all other offers are the
	// same for a 15.30 client, which is not sent these two
	HuntingTaskShopOffer elitePromotion;
	elitePromotion.offerType = HUNTING_SHOP_OFFER_ELITE_BONUS_PROMOTION;
	elitePromotion.name = "Bonus Promotion Point (Elite Bounty Points)";
	shopOffers.push_back(elitePromotion);

	HuntingTaskShopOffer rerollLimit;
	rerollLimit.offerType = HUNTING_SHOP_OFFER_REROLL_LIMIT;
	rerollLimit.name = "Increased Reroll Token Limit";
	rerollLimit.price = ELITE_SHOP_REROLL_LIMIT_PRICE;
	shopOffers.push_back(rerollLimit);
}

bool IOWeeklyTasks::isEliteShopOffer(const HuntingTaskShopOffer &offer) {
	return offer.offerType == HUNTING_SHOP_OFFER_ELITE_BONUS_PROMOTION || offer.offerType == HUNTING_SHOP_OFFER_REROLL_LIMIT;
}

uint32_t IOWeeklyTasks::getPromotionPointPrice(uint16_t alreadyPurchased) {
	if (alreadyPurchased >= SHOP_MAX_PROMOTION_POINTS) {
		return 0;
	}
	const uint32_t n = alreadyPurchased + 1;
	return 100 + 50 * n * (n - 1);
}

uint8_t IOWeeklyTasks::getEliteOfferStatus(const std::shared_ptr<Player> &player, const HuntingTaskShopOffer &offer) {
	if (!player) {
		return HUNTING_SHOP_STATUS_NOT_AVAILABLE;
	}

	const uint32_t elitePoints = g_iobountytasks().getEliteBountyPoints(player);
	if (offer.offerType == HUNTING_SHOP_OFFER_ELITE_BONUS_PROMOTION) {
		const uint16_t bought = player->wheel()->getEliteBountyShopExtraPoints();
		if (bought >= SHOP_MAX_PROMOTION_POINTS) {
			return HUNTING_SHOP_STATUS_BOUGHT;
		}
		return elitePoints < getPromotionPointPrice(bought) ? HUNTING_SHOP_STATUS_NOT_ENOUGH_HTP : HUNTING_SHOP_STATUS_AVAILABLE;
	}

	if (offer.offerType == HUNTING_SHOP_OFFER_REROLL_LIMIT) {
		if (player->getBountyTaskData().rerollLimitUpgraded) {
			return HUNTING_SHOP_STATUS_BOUGHT;
		}
		return elitePoints < offer.price ? HUNTING_SHOP_STATUS_NOT_ENOUGH_HTP : HUNTING_SHOP_STATUS_AVAILABLE;
	}

	return HUNTING_SHOP_STATUS_NOT_AVAILABLE;
}

void IOWeeklyTasks::buyEliteShopOffer(const std::shared_ptr<Player> &player, const HuntingTaskShopOffer &offer) {
	// A 15.30 client is never sent these offers, so it cannot buy them
	if (!player->isWinter2026()) {
		g_logger().warn("[IOWeeklyTasks::buyEliteShopOffer] - Player {} tried to buy '{}' without a 15.40 client", player->getName(), offer.name);
		return;
	}

	if (offer.offerType == HUNTING_SHOP_OFFER_ELITE_BONUS_PROMOTION) {
		const uint16_t bought = player->wheel()->getEliteBountyShopExtraPoints();
		if (bought >= SHOP_MAX_PROMOTION_POINTS) {
			player->sendMessageDialog("You have already purchased the maximum number of promotion points.");
			player->sendHuntingTaskShopData();
			return;
		}

		const uint32_t price = getPromotionPointPrice(bought);
		if (!g_iobountytasks().removeEliteBountyPoints(player, price)) {
			player->sendMessageDialog("You don't have enough Elite Bounty Points to purchase this offer.");
			player->sendHuntingTaskShopData();
			return;
		}

		player->wheel()->addEliteBountyShopExtraPoints(1);
		// Saved at once, like the Hunting Task Points pool, so a crash cannot lose a paid point
		player->wheel()->saveKVEliteBountyShopExtraPoints();
		player->sendTextMessage(MESSAGE_STATUS, "You have purchased an extra Wheel of Destiny promotion point.");
		player->wheel()->sendOpenWheelWindow(player->getID());
	} else if (offer.offerType == HUNTING_SHOP_OFFER_REROLL_LIMIT) {
		if (player->getBountyTaskData().rerollLimitUpgraded) {
			player->sendMessageDialog("You have already increased your reroll token limit.");
			player->sendHuntingTaskShopData();
			return;
		}

		if (!g_iobountytasks().removeEliteBountyPoints(player, offer.price)) {
			player->sendMessageDialog("You don't have enough Elite Bounty Points to purchase this offer.");
			player->sendHuntingTaskShopData();
			return;
		}

		g_iobountytasks().setRerollLimitUpgraded(player);
		player->sendTextMessage(MESSAGE_STATUS, fmt::format("You can now store up to {} reroll tokens.", IOBountyTasks::getMaxRerollTokens(player->getBountyTaskData())));
		player->sendBountyTaskData();
	}

	player->sendHuntingTaskShopData();
}

void IOWeeklyTasks::initializeDeliveryItems() {
	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	deliveryItems.clear();

	lua_State* L = g_luaEnvironment().getLuaState();
	if (!L) {
		g_logger().warn("[IOWeeklyTasks::initializeDeliveryItems] - Lua state not available");
		return;
	}

	lua_getglobal(L, "WEEKLY_DELIVERY_ITEMS");
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		g_logger().warn("[IOWeeklyTasks::initializeDeliveryItems] - WEEKLY_DELIVERY_ITEMS table not found in Lua, "
		                "check data/scripts/lib/task_board_delivery_items.lua");
		return;
	}

	lua_pushnil(L);
	while (lua_next(L, -2) != 0) {
		if (lua_istable(L, -1)) {
			DeliveryItemDef item;

			lua_getfield(L, -1, "itemId");
			item.itemId = static_cast<uint16_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			lua_getfield(L, -1, "count");
			item.count = static_cast<uint16_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			// Optional per-row minimum. Retail asks for a random amount between half and the
			// full count, so an absent (or nonsensical) minCount falls back to count / 2.
			lua_getfield(L, -1, "minCount");
			item.minCount = static_cast<uint16_t>(lua_tointeger(L, -1));
			lua_pop(L, 1);

			if (item.minCount == 0 || item.minCount > item.count) {
				item.minCount = static_cast<uint16_t>(std::max(1, item.count / 2));
			}

			if (item.itemId > 0 && item.count > 0) {
				deliveryItems.push_back(item);
			}
		}
		lua_pop(L, 1);
	}

	lua_pop(L, 1);

	g_logger().info("Loaded {} weekly task delivery items from Lua", deliveryItems.size());
}

void IOWeeklyTasks::initializeResetTimestamp() {
	globalResetTimestamp = getNextResetTimestamp();
	const uint32_t now = static_cast<uint32_t>(std::time(nullptr));
	const std::string remaining = formatTimeUntilReset(now, globalResetTimestamp);
	g_logger().info(
		"Next weekly reset: {} (timestamp: {}, in: {})",
		formatDate(static_cast<time_t>(globalResetTimestamp)),
		globalResetTimestamp,
		remaining
	);
}

void IOWeeklyTasks::checkWeeklyResetOnStartup() {
	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	const auto now = static_cast<uint32_t>(std::time(nullptr));

	// Anchor on the most recent PAST reset boundary, computed directly from `now`.
	// This replaces the old (getNextResetTimestamp() - WEEK_SECONDS) form, which
	// flip-flopped by a full week depending on whether the process happened to read
	// the clock a fraction of a second before vs. after the configured save time on
	// the reset day. With globalServerSaveShutdown the restart lands right around the
	// save second, so the old logic could compute currentReset = LAST week, see the
	// stored timestamp already covering it, and SKIP the reset entirely - distributing
	// no rewards while players' boards still got reset on login. That was the recurring
	// weekly loss. getLastResetBoundary() is monotonic and immune to that timing.
	const uint32_t currentResetTimestamp = getLastResetBoundary();
	if (currentResetTimestamp < WEEK_SECONDS) {
		return;
	}

	// If we've not reached this reset boundary yet, nothing to process.
	if (now < currentResetTimestamp) {
		return;
	}

	int32_t lastProcessedReset = 0;
	if (!DatabaseManager::getDatabaseConfig(WEEKLY_TASKS_LAST_RESET_CONFIG, lastProcessedReset)) {
		lastProcessedReset = 0;
	}

	// Skip only if we have ALREADY processed the CURRENT reset boundary. Because the
	// boundary is now derived directly from `now` (not from a future timestamp that can
	// shift by a week), a simple "stored >= current boundary" comparison is exact: once a
	// new week's boundary passes, lastProcessedReset is strictly less than it and the
	// reset fires; right after firing we store currentResetTimestamp, so it cannot
	// double-fire within the same week.
	if (static_cast<uint32_t>(lastProcessedReset) >= currentResetTimestamp) {
		return;
	}

	markAllPlayersForRewardDistribution();
	// Store the boundary timestamp (not `now`) so the value is deterministic and never
	// drifts with late startups or delayed restarts.
	DatabaseManager::registerDatabaseConfig(WEEKLY_TASKS_LAST_RESET_CONFIG, static_cast<int32_t>(currentResetTimestamp));
	g_logger().info(
		"Processed weekly reset boundary {} and marked active players",
		currentResetTimestamp
	);
}

uint32_t IOWeeklyTasks::getResetTimestamp() const {
	return globalResetTimestamp;
}

uint32_t IOWeeklyTasks::getLastResetBoundary() {
	auto time_t_now = std::time(nullptr);
	std::tm tm_buf {};
#ifdef _WIN32
	localtime_s(&tm_buf, &time_t_now);
#else
	localtime_r(&time_t_now, &tm_buf);
#endif
	std::tm* tm_now = &tm_buf;

	int resetDay = parseDayOfWeek(g_configManager().getString(WEEKLY_TASKS_RESET_DAY));

	const auto serverSaveTime = g_configManager().getString(GLOBAL_SERVER_SAVE_TIME);
	std::vector<int32_t> timeParams = vectorAtoi(explodeString(serverSaveTime, ":"));
	int32_t saveHour = timeParams.size() > 0 ? timeParams[0] : 6;
	int32_t saveMin = timeParams.size() > 1 ? timeParams[1] : 0;
	int32_t saveSec = timeParams.size() > 2 ? timeParams[2] : 0;

	// globalServerSaveTime is when the save sequence is TRIGGERED, but the actual snapshot /
	// shutdown (and thus markAllPlayersForRewardDistribution) happens notifyDuration minutes
	// later, after the logout-warning countdown. Anchor the reset boundary on that real
	// shutdown moment so it matches when player data is actually frozen, not when the warning
	// starts. mktime() normalizes any minute overflow (e.g. 50 + 5 = 55, 58 + 5 -> +1h).
	saveMin += g_configManager().getNumber(GLOBAL_SERVER_SAVE_NOTIFY_DURATION);

	// Days since the most recent reset day (0..6). If today IS the reset day this is 0.
	int daysSinceReset = (7 + tm_now->tm_wday - resetDay) % 7;

	// Build the reset day at save time for the candidate boundary (this week's reset day).
	std::tm boundary = *tm_now;
	boundary.tm_mday -= daysSinceReset;
	boundary.tm_hour = saveHour;
	boundary.tm_min = saveMin;
	boundary.tm_sec = saveSec;
	boundary.tm_isdst = -1;
	auto boundaryTimeT = std::mktime(&boundary);

	// If that boundary is still in the future (today is the reset day but the save time
	// hasn't been reached yet), step back a full week to the previous reset.
	if (boundaryTimeT > time_t_now) {
		boundary.tm_mday -= 7;
		boundary.tm_isdst = -1;
		boundaryTimeT = std::mktime(&boundary);
	}

	return static_cast<uint32_t>(boundaryTimeT);
}

uint32_t IOWeeklyTasks::getNextResetTimestamp() {
	auto time_t_now = std::time(nullptr);
	std::tm tm_buf {};
#ifdef _WIN32
	localtime_s(&tm_buf, &time_t_now);
#else
	localtime_r(&time_t_now, &tm_buf);
#endif
	std::tm* tm_now = &tm_buf;

	// Get configured reset day from config string (e.g. "monday", "tuesday", etc.)
	int resetDay = parseDayOfWeek(g_configManager().getString(WEEKLY_TASKS_RESET_DAY));

	// Parse server save time from config (e.g. "16:20:00") — this is LOCAL time
	const auto serverSaveTime = g_configManager().getString(GLOBAL_SERVER_SAVE_TIME);
	std::vector<int32_t> timeParams = vectorAtoi(explodeString(serverSaveTime, ":"));
	int32_t saveHour = timeParams.size() > 0 ? timeParams[0] : 6;
	int32_t saveMin = timeParams.size() > 1 ? timeParams[1] : 0;
	int32_t saveSec = timeParams.size() > 2 ? timeParams[2] : 0;

	// Account for the notify-warning countdown: the real shutdown (when data is frozen and
	// the reset is applied) is notifyDuration minutes after the configured trigger time.
	// Keep this in lockstep with getLastResetBoundary() so the displayed "next reset" matches
	// the actual boundary. mktime() below normalizes any minute overflow into the hour.
	saveMin += g_configManager().getNumber(GLOBAL_SERVER_SAVE_NOTIFY_DURATION);

	// Calculate days until next reset day
	// tm_wday: 0=Sunday, 1=Monday, ..., 6=Saturday
	int daysUntilReset = (7 + resetDay - tm_now->tm_wday) % 7;
	if (daysUntilReset == 0) {
		// Today IS the reset day — check if SS already passed
		std::tm todaySS = *tm_now;
		todaySS.tm_hour = saveHour;
		todaySS.tm_min = saveMin;
		todaySS.tm_sec = saveSec;
		todaySS.tm_isdst = -1;
		auto todaySSTimeT = std::mktime(&todaySS);
		if (time_t_now >= todaySSTimeT) {
			// Already past SS → next reset is next week
			daysUntilReset = 7;
		}
		// else: before SS → next reset is TODAY (daysUntilReset stays 0)
	}

	// Build next reset day at server save time (local time)
	std::tm nextReset = *tm_now;
	nextReset.tm_mday += daysUntilReset;
	nextReset.tm_hour = saveHour;
	nextReset.tm_min = saveMin;
	nextReset.tm_sec = saveSec;
	nextReset.tm_isdst = -1;

	// mktime normalizes the struct and converts local time → time_t (UTC epoch)
	auto nextResetTimeT = std::mktime(&nextReset);
	return static_cast<uint32_t>(nextResetTimeT);
}

void IOWeeklyTasks::markAllPlayersForRewardDistribution() {
	Database &db = Database::getInstance();
	// Mark all players who either have active task blobs OR have pending reward points.
	// Using only LENGTH(kill_tasks)>0 misses players who completed tasks but had their
	// blobs cleared (e.g. by a mid-week regen or because they were online during shutdown).
	if (!db.executeQuery("UPDATE `player_weekly_tasks` SET `needs_reward` = 1 WHERE LENGTH(`kill_tasks`) > 0 OR `reward_hunting_points` > 0")) {
		g_logger().warn("Failed to mark players for reward distribution");
	} else {
		g_logger().info("Marked all active players for weekly reward distribution");
	}

	// Also update in-memory state for any currently online players.
	// Without this, the next periodic savePlayer() would overwrite the DB's needs_reward=1
	// back to 0 (from the in-memory false value), silently losing their rewards.
	for (const auto &[id, onlinePlayer] : g_game().getPlayers()) {
		if (!onlinePlayer) {
			continue;
		}
		auto &weeklyData = onlinePlayer->getWeeklyTaskData();
		if (!weeklyData.killTasks.empty() || weeklyData.rewardHuntingTasksPoints > 0) {
			weeklyData.needsRewardDistribution = true;
		}
	}
}

uint16_t IOWeeklyTasks::getAnyCreatureKillCount(uint8_t difficulty) {
	// Fixed kill counts per difficulty: Beginner=1000, Adept=2000, Expert=3000, Master=4000
	switch (difficulty) {
		case 0:
			return 1000;
		case 1:
			return 2000;
		case 2:
			return 3000;
		case 3:
			return 4000;
		default:
			return 1000;
	}
}

uint16_t IOWeeklyTasks::rollDeliveryCount(const DeliveryItemDef &deliveryItem) {
	// Retail delivery tasks ask for a random amount between the item's published minimum
	// and maximum (TibiaWiki "Delivery Task": Swampling Club 25-50, Golden Legs 5-10,
	// Pirate Coin 250-500, ...). The roll happens once, when the task is generated, and is
	// then stored in the player's task blob.
	if (deliveryItem.minCount >= deliveryItem.count) {
		return deliveryItem.count;
	}

	return static_cast<uint16_t>(uniform_random(deliveryItem.minCount, deliveryItem.count));
}

uint16_t IOWeeklyTasks::getTaskKillCount(uint32_t /*playerLevel*/, uint8_t difficulty) const {
	// Kill counts per difficulty - random within range (same pattern as bounty tasks)
	// Beginner: 50-100, Adept: 100-200, Expert: 200-300, Master: 300-600
	uint16_t minKills = 50;
	uint16_t maxKills = 100;

	switch (difficulty) {
		case 0: // Beginner
			minKills = 50;
			maxKills = 100;
			break;
		case 1: // Adept
			minKills = 100;
			maxKills = 200;
			break;
		case 2: // Expert
			minKills = 200;
			maxKills = 300;
			break;
		case 3: // Master
			minKills = 300;
			maxKills = 600;
			break;
	}

	return static_cast<uint16_t>(uniform_random(minKills, maxKills));
}

uint32_t IOWeeklyTasks::calculateRewardExp(uint32_t playerLevel, uint8_t difficulty) const {
	// XP per task formula (from Tibia Wiki):
	// Level <= 82:    25L^2 - 75L + 100
	// Level 83-999:   ROUND(1994.008 * L)
	// Level >= 1000:  2L^2 - 6L + 8
	// Difficulty only defines the XP cap
	uint64_t L = playerLevel;
	uint32_t exp;

	if (L <= 82) {
		exp = static_cast<uint32_t>(25 * L * L - 75 * L + 100);
	} else if (L < 1000) {
		exp = static_cast<uint32_t>(std::lround(1994.008 * L));
	} else {
		exp = static_cast<uint32_t>(2 * L * L - 6 * L + 8);
	}

	// Apply XP cap based on difficulty
	// Beginner: max 200,000 / Adept: max 800,000 / Expert: max 3,000,000 / Master: no limit
	uint32_t expCap = getExpCap(difficulty);
	if (expCap > 0 && exp > expCap) {
		exp = expCap;
	}

	return exp;
}

uint32_t IOWeeklyTasks::getExpCap(uint8_t difficulty) {
	switch (difficulty) {
		case 0:
			return 200000; // Beginner
		case 1:
			return 800000; // Adept
		case 2:
			return 3000000; // Expert
		case 3:
			return 0; // Master: no limit
		default:
			return 200000;
	}
}

uint32_t IOWeeklyTasks::getMinLevelForDifficulty(uint8_t difficulty) {
	switch (difficulty) {
		case 0:
			return 8; // Beginner
		case 1:
			return 30; // Adept
		case 2:
			return 150; // Expert
		case 3:
			return 300; // Master
		default:
			return 8;
	}
}

uint8_t IOWeeklyTasks::getUnlockedDifficulty(uint32_t playerLevel) {
	// Beginner(lvl 8), Adept(lvl 30), Expert(lvl 150), Master(lvl 300)
	if (playerLevel >= 300) {
		return 3; // Master
	} else if (playerLevel >= 150) {
		return 2; // Expert
	} else if (playerLevel >= 30) {
		return 1; // Adept
	}
	return 0; // Beginner
}

void IOWeeklyTasks::recalculateWeeklyTaskRewards(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	if (!g_configManager().getBoolean(WEEKLY_TASKS_ENABLED)) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	// Only recalculate if the player has active weekly tasks
	if (weeklyData.killTasks.empty()) {
		return;
	}

	// Recalculate XP reward based on current level
	weeklyData.killTaskRewardExp = calculateRewardExp(player->getLevel(), weeklyData.weeklyDifficulty);
	weeklyData.deliveryTaskRewardExp = calculateRewardExp(player->getLevel(), weeklyData.weeklyDifficulty);
}

void IOWeeklyTasks::recalculateWeeklyRewardValues(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();
	uint8_t totalCompleted = weeklyData.completedKillTasks + weeklyData.completedDeliveryTasks;

	// HTP = (completedKillTasks * htpPerKill + completedDeliveryTasks * 75) * multiplier
	uint32_t htpPerKillTask = getHTPPerKillTask(weeklyData.weeklyDifficulty);
	uint32_t baseHTP = (weeklyData.completedKillTasks * htpPerKillTask) + (weeklyData.completedDeliveryTasks * 75);
	uint8_t multiplier = getHTPMultiplier(totalCompleted);
	weeklyData.rewardHuntingTasksPoints = baseHTP * multiplier * WEEKLY_TASKS_REWARD_RATE;

	// Soulseals = total completed tasks, times the JustRL reward rate (must match distributeWeeklyRewards)
	weeklyData.rewardSoulseals = totalCompleted * WEEKLY_TASKS_REWARD_RATE;
}

uint8_t IOWeeklyTasks::getPlayerOfferStatus(const std::shared_ptr<Player> &player, const HuntingTaskShopOffer &offer) const {
	if (!player) {
		return HUNTING_SHOP_STATUS_NOT_AVAILABLE;
	}

	switch (offer.offerType) {
		case HUNTING_SHOP_OFFER_OUTFIT: {
			// Check if player already has this outfit with the specific addon
			if (player->canWearOutfit(static_cast<uint16_t>(offer.looktypeOrItemId), offer.addon)) {
				return HUNTING_SHOP_STATUS_BOUGHT;
			}
			// Addon 1 or 2: check if player has the base outfit
			if (offer.addon > 0 && !player->canWearOutfit(static_cast<uint16_t>(offer.looktypeOrItemId), 0)) {
				return HUNTING_SHOP_STATUS_REQUIRES_OUTFIT; // "Requires base outfit"
			}
			return HUNTING_SHOP_STATUS_AVAILABLE;
		}
		case HUNTING_SHOP_OFFER_MOUNT: {
			auto mount = g_game().mounts->getMountByClientID(static_cast<uint16_t>(offer.looktypeOrItemId));
			if (mount && player->hasMount(mount)) {
				return HUNTING_SHOP_STATUS_BOUGHT;
			}
			return HUNTING_SHOP_STATUS_AVAILABLE;
		}
		case HUNTING_SHOP_OFFER_WEEKLY_EXPANSION: {
			if (player->hasWeeklyTaskExpansion()) {
				return HUNTING_SHOP_STATUS_BOUGHT;
			}
			return HUNTING_SHOP_STATUS_AVAILABLE;
		}
		case HUNTING_SHOP_OFFER_ITEM:
		case HUNTING_SHOP_OFFER_ITEM_DOUBLE: {
			return HUNTING_SHOP_STATUS_AVAILABLE;
		}
		case HUNTING_SHOP_OFFER_BONUS_PROMOTION: {
			uint16_t alreadyPurchased = player->wheel()->getExtraPointsFromHuntingTaskShop();
			if (alreadyPurchased >= 50) {
				return HUNTING_SHOP_STATUS_BOUGHT;
			}
			return HUNTING_SHOP_STATUS_AVAILABLE;
		}
		default:
			return HUNTING_SHOP_STATUS_NOT_AVAILABLE;
	}
}

void IOWeeklyTasks::ensureWeeklyTaskCount(const std::shared_ptr<Player> &player) {
	if (!player) {
		return;
	}

	auto &weeklyData = player->getWeeklyTaskData();

	// Only adjust if tasks have been generated (non-empty state)
	if (weeklyData.killTasks.empty() && weeklyData.deliveryTasks.empty()) {
		return;
	}

	bool hasExpansion = player->hasWeeklyTaskExpansion();
	uint8_t maxKillTasks = hasExpansion ? WEEKLY_KILL_TASKS_EXPANSION : WEEKLY_KILL_TASKS_NORMAL;
	uint8_t maxDeliveryTasks = hasExpansion ? WEEKLY_DELIVERY_TASKS_EXPANSION : WEEKLY_DELIVERY_TASKS_NORMAL;

	// === Kill Tasks ===
	if (weeklyData.killTasks.size() > maxKillTasks) {
		weeklyData.killTasks.resize(maxKillTasks);
	} else if (weeklyData.killTasks.size() < maxKillTasks) {
		// Build blacklist from existing tasks
		std::vector<uint16_t> blackList;
		for (const auto &task : weeklyData.killTasks) {
			blackList.push_back(task.raceId);
		}

		const auto &bestiaryList = g_game().getBestiaryList();
		if (!bestiaryList.empty()) {
			auto maxIndex = static_cast<int32_t>(bestiaryList.size() - 1);
			uint16_t tries = 0;
			while (weeklyData.killTasks.size() < maxKillTasks && tries < 500) {
				uint16_t raceId = (*(std::next(bestiaryList.begin(), uniform_random(0, maxIndex)))).first;
				tries++;

				if (std::count(blackList.begin(), blackList.end(), raceId) != 0) {
					continue;
				}

				blackList.push_back(raceId);
				const auto mtype = g_monsters().getMonsterTypeByRaceId(raceId);
				if (!mtype || mtype->isBoss() || mtype->info.experience == 0 || !mtype->info.isPreyable || mtype->info.isPreyExclusive) {
					continue;
				}

				bool validForDifficulty = false;
				switch (weeklyData.weeklyDifficulty) {
					case 0:
						validForDifficulty = (mtype->info.bestiaryStars <= 1);
						break;
					case 1:
						validForDifficulty = (mtype->info.bestiaryStars <= 3);
						break;
					case 2:
						validForDifficulty = (mtype->info.bestiaryStars >= 3 && mtype->info.bestiaryStars <= 4);
						break;
					case 3:
						validForDifficulty = (mtype->info.bestiaryStars >= 4);
						break;
				}

				if (!validForDifficulty) {
					continue;
				}

				WeeklyKillTask task;
				task.raceId = raceId;
				task.totalKills = getTaskKillCount(player->getLevel(), weeklyData.weeklyDifficulty);
				task.currentKills = 0;
				weeklyData.killTasks.push_back(task);
			}
		}
	}

	// === Delivery Tasks ===
	if (weeklyData.deliveryTasks.size() > maxDeliveryTasks) {
		weeklyData.deliveryTasks.resize(maxDeliveryTasks);
	} else if (weeklyData.deliveryTasks.size() < maxDeliveryTasks && !deliveryItems.empty()) {
		// Build blacklist from existing delivery tasks
		std::vector<uint16_t> usedItemIds;
		for (const auto &task : weeklyData.deliveryTasks) {
			usedItemIds.push_back(task.itemId);
		}

		uint16_t tries = 0;
		while (weeklyData.deliveryTasks.size() < maxDeliveryTasks && tries < 500) {
			uint16_t randomIndex = uniform_random(0, static_cast<int32_t>(deliveryItems.size() - 1));
			const auto &deliveryItem = deliveryItems[randomIndex];
			tries++;

			if (std::count(usedItemIds.begin(), usedItemIds.end(), deliveryItem.itemId) != 0) {
				continue;
			}
			usedItemIds.push_back(deliveryItem.itemId);

			WeeklyDeliveryTask task;
			task.index = static_cast<uint8_t>(weeklyData.deliveryTasks.size());
			task.itemId = deliveryItem.itemId;
			task.totalItems = rollDeliveryCount(deliveryItem);
			task.collectedItems = 0;
			task.delivered = 0;
			weeklyData.deliveryTasks.push_back(task);
		}
	}
}
