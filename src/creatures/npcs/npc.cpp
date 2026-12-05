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

#include "creatures/npcs/npc.hpp"

#include "config/configmanager.hpp"
#include "creatures/creature.hpp"
#include "creatures/npcs/npcs.hpp"
#include "creatures/players/player.hpp"
#include "game/game.hpp"
#include "game/scheduling/dispatcher.hpp"
#include "lib/metrics/metrics.hpp"
#include "lua/callbacks/creaturecallback.hpp"
#include "lua/global/shared_object.hpp"
#include "map/spectators.hpp"

int32_t Npc::despawnRange;
int32_t Npc::despawnRadius;

uint32_t Npc::npcAutoID = 0x80000000;

std::shared_ptr<Npc> Npc::createNpc(const std::string &name) {
	const auto &npcType = g_npcs().getNpcType(name);
	if (!npcType) {
		return nullptr;
	}
	return std::make_shared<Npc>(npcType);
}

Npc::Npc(const std::shared_ptr<NpcType> &npcType) :
	Creature(),
	strDescription(npcType->nameDescription),
	npcType(npcType) {
	defaultOutfit = npcType->info.outfit;
	currentOutfit = npcType->info.outfit;
	const float multiplier = g_configManager().getFloat(RATE_NPC_HEALTH);
	health = npcType->info.health * multiplier;
	healthMax = npcType->info.healthMax * multiplier;
	baseSpeed = npcType->info.baseSpeed;
	internalLight = npcType->info.light;
	floorChange = npcType->info.floorChange;

	// register creature events
	for (const std::string &scriptName : npcType->info.scripts) {
		if (!registerCreatureEvent(scriptName)) {
			g_logger().warn("Unknown event name: {}", scriptName);
		}
	}
}

Npc &Npc::getInstance() {
	return inject<Npc>();
}

std::shared_ptr<Npc> Npc::getNpc() {
	return static_self_cast<Npc>();
}

std::shared_ptr<const Npc> Npc::getNpc() const {
	return static_self_cast<Npc>();
}

void Npc::setID() {
	if (id == 0) {
		id = npcAutoID++;
	}
}

void Npc::addList() {
	g_game().addNpc(static_self_cast<Npc>());
}

const std::string &Npc::getName() const {
	return npcType->name;
}

// Real npc name, set on npc creation "createNpcType(typeName)"
const std::string &Npc::getTypeName() const {
	return npcType->typeName;
}

const std::string &Npc::getNameDescription() const {
	return npcType->nameDescription;
}

std::string Npc::getDescription(int32_t) {
	return strDescription + '.';
}

void Npc::setName(std::string newName) const {
	npcType->name = std::move(newName);
}

CreatureType_t Npc::getType() const {
	return CREATURETYPE_NPC;
}

const Position &Npc::getMasterPos() const {
	return masterPos;
}

void Npc::setMasterPos(Position pos) {
	masterPos = pos;
}

uint8_t Npc::getSpeechBubble() const {
	return npcType->info.speechBubble;
}

void Npc::setSpeechBubble(const uint8_t bubble) const {
	npcType->info.speechBubble = bubble;
}

uint16_t Npc::getCurrency() const {
	return npcType->info.currencyId;
}

void Npc::setCurrency(uint16_t currency) {
	npcType->info.currencyId = currency;
}

const std::vector<ShopBlock> &Npc::getShopItemVector(uint32_t playerGUID) const {
	if (playerGUID != 0) {
		auto it = shopPlayers.find(playerGUID);
		if (it != shopPlayers.end() && !it->second.empty()) {
			return it->second;
		}
	}

	return npcType->info.shopItemVector;
}

bool Npc::isPushable() {
	return npcType->info.pushable;
}

bool Npc::isAttackable() const {
	return false;
}

void Npc::removeList() {
	g_game().removeNpc(static_self_cast<Npc>());
}

bool Npc::canInteract(const Position &pos, uint32_t range /* = 4 */) {
	if (pos.z != getPosition().z) {
		return false;
	}
	return Creature::canSee(getPosition(), pos, range, range);
}

bool Npc::canSeeInvisibility() const {
	return true;
}

RespawnType Npc::getRespawnType() const {
	return npcType->info.respawnType;
}

void Npc::setSpawnNpc(const std::shared_ptr<SpawnNpc> &newSpawn) {
	spawnNpc = newSpawn; // stores as weak_ptr — no shared ownership
}

bool Npc::isInteractingWithPlayer(uint32_t playerId) {
	if (playerInteractions.empty()) {
		return false;
	}

	if (!playerInteractions.contains(playerId)) {
		return false;
	}
	return true;
}

bool Npc::isPlayerInteractingOnTopic(uint32_t playerId, uint16_t topicId) {
	if (playerInteractions.empty()) {
		return false;
	}

	auto it = playerInteractions.find(playerId);
	if (it == playerInteractions.end()) {
		return false;
	}
	return it->second == topicId;
}

void Npc::onCreatureAppear(const std::shared_ptr<Creature> &creature, bool isLogin) {
	Creature::onCreatureAppear(creature, isLogin);

	if (const auto &player = creature->getPlayer()) {
		onPlayerAppear(player);
	}

	// onCreatureAppear(self, creature)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.creatureAppearEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(creature);
	}

	if (callback.persistLuaState()) {
		return;
	}
}

void Npc::onRemoveCreature(const std::shared_ptr<Creature> &creature, bool isLogout) {
	Creature::onRemoveCreature(creature, isLogout);

	// onCreatureDisappear(self, creature)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.creatureDisappearEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(creature);
	}

	if (callback.persistLuaState()) {
		return;
	}

	if (const auto &player = creature->getPlayer()) {
		removeShopPlayer(player->getGUID());
		onPlayerDisappear(player);
	}

	if (const auto &spawn = spawnNpc.lock()) {
		spawn->startSpawnNpcCheck();
	}
}

void Npc::onCreatureMove(const std::shared_ptr<Creature> &creature, const std::shared_ptr<Tile> &newTile, const Position &newPos, const std::shared_ptr<Tile> &oldTile, const Position &oldPos, bool teleport) {
	Creature::onCreatureMove(creature, newTile, newPos, oldTile, oldPos, teleport);

	// onCreatureMove(self, creature, oldPosition, newPosition)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.creatureMoveEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(creature);
		callback.pushPosition(oldPos);
		callback.pushPosition(newPos);
	}

	if (callback.persistLuaState()) {
		return;
	}

	if (creature == getNpc() && !canInteract(oldPos)) {
		resetPlayerInteractions();
		closeAllShopWindows();
	}

	if (const auto &player = creature->getPlayer()) {
		handlePlayerMove(player, newPos);
	}
}

void Npc::manageIdle() {
	if (creatureCheck && playerSpectators.empty()) {
		Game::removeCreatureCheck(static_self_cast<Npc>());
	} else if (!creatureCheck) {
		g_game().addCreatureCheck(static_self_cast<Npc>());
	}
}

void Npc::onPlayerAppear(const std::shared_ptr<Player> &player) {
	if (player->hasFlag(PlayerFlags_t::IgnoredByNpcs) || playerSpectators.contains(player->getID())) {
		return;
	}
	playerSpectators.emplace(player->getID());
	manageIdle();
}

void Npc::onPlayerDisappear(const std::shared_ptr<Player> &player) {
	removePlayerInteraction(player);
	if (!player->hasFlag(PlayerFlags_t::IgnoredByNpcs) && playerSpectators.contains(player->getID())) {
		playerSpectators.erase(player->getID());
		manageIdle();
	}
}

void Npc::onCreatureSay(const std::shared_ptr<Creature> &creature, SpeakClasses type, const std::string &text) {
	Creature::onCreatureSay(creature, type, text);

	if (!creature->getPlayer()) {
		return;
	}

	// onCreatureSay(self, creature, type, message)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.creatureSayEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(creature);
		callback.pushNumber(type);
		callback.pushString(text);
	}

	if (callback.persistLuaState()) {
		return;
	}
}

void Npc::onThinkSound(uint32_t interval) {
	if (npcType->info.soundSpeedTicks == 0) {
		return;
	}

	soundTicks += interval;
	if (soundTicks >= npcType->info.soundSpeedTicks) {
		soundTicks = 0;

		if (!npcType->info.soundVector.empty() && (npcType->info.soundChance >= static_cast<uint32_t>(uniform_random(1, 100)))) {
			const auto index = uniform_random(0, npcType->info.soundVector.size() - 1);
			g_game().sendSingleSoundEffect(static_self_cast<Npc>()->getPosition(), npcType->info.soundVector[index], getNpc());
		}
	}
}

void Npc::onThink(uint32_t interval) {
	Creature::onThink(interval);

	// onThink(self, interval)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.thinkEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushNumber(interval);
	}

	if (callback.persistLuaState()) {
		return;
	}

	if (!npcType->canSpawn(position)) {
		g_game().removeCreature(static_self_cast<Npc>());
		return;
	}

	if (!isInSpawnRange(position)) {
		g_game().internalTeleport(static_self_cast<Npc>(), masterPos);
		resetPlayerInteractions();
		closeAllShopWindows();
	}

	if (!playerSpectators.empty()) {
		onThinkYell(interval);
		onThinkWalk(interval);
		onThinkSound(interval);
	}
}

uint64_t Npc::calculateBagCost(const ItemType &itemType, uint64_t amount, bool ignoreCap, bool inBackpacks) {
	constexpr uint64_t shoppingBagPrice = 20;
	constexpr uint64_t shoppingBagSlots = 20;

	// One unit per item object Game::createItemBatch() will build: a full stack for a stackable
	// item, one per item otherwise, and wrappables always one at a time (they become decoration
	// kits). Mirrors the countPerItem loop in createItemBatch exactly.
	const uint64_t units = itemType.isWrappable() || !itemType.stackable || itemType.stackSize == 0
		? amount
		: (amount + itemType.stackSize - 1) / itemType.stackSize;

	// With "ignore capacity" Game::addItemBatch() takes its dropOnMap branch, which ignores
	// autoContainerId entirely and instead counts every created item that is itself a container.
	// So no shopping bags, but buying actual containers is charged one bag price each. Wrappables
	// are created as decoration kits, which are not containers, so they never count.
	if (ignoreCap) {
		return !itemType.isWrappable() && itemType.isContainer() ? units * shoppingBagPrice : 0;
	}

	if (!inBackpacks) {
		return 0;
	}

	// addItemBatch() calls setupDestination() once up front, so the first bag exists even when no
	// item is created, and again whenever the current bag runs out of free slots. Items that
	// internalCollectManagedItems() routes into the player's own containers do not fill the bag,
	// so the real count can only come out lower than this -- which is what makes it a safe bound.
	const uint64_t bags = (units + shoppingBagSlots - 1) / shoppingBagSlots;
	return (bags > 0 ? bags : 1) * shoppingBagPrice;
}

void Npc::onPlayerBuyItem(const std::shared_ptr<Player> &player, uint16_t itemId, uint8_t subType, uint16_t amount, bool ignore, bool inBackpacks) {
	if (player == nullptr) {
		g_logger().error("[Npc::onPlayerBuyItem] - Player is nullptr");
		return;
	}

	// Check if the player not have empty slots or the item is not a container
	if (!ignore && (player->getFreeBackpackSlots() == 0 && (player->getInventoryItem(CONST_SLOT_BACKPACK) || (!Item::items[itemId].isContainer() || !(Item::items[itemId].slotPosition & SLOTP_BACKPACK))))) {
		player->sendCancelMessage(RETURNVALUE_NOTENOUGHROOM);
		return;
	}

	// shoppingBagPrice lives in calculateBagCost() now; shoppingBagSlots is still used by the
	// capacity estimate below.
	constexpr uint32_t shoppingBagSlots = 20;
	const ItemType &itemType = Item::items[itemId];
	if (const std::shared_ptr<Tile> &tile = ignore ? player->getTile() : nullptr; tile) {
		double slotsNedeed;
		if (itemType.stackable) {
			slotsNedeed = inBackpacks ? std::ceil(std::ceil(static_cast<double>(amount) / itemType.stackSize) / shoppingBagSlots) : std::ceil(static_cast<double>(amount) / itemType.stackSize);
		} else {
			slotsNedeed = inBackpacks ? std::ceil(static_cast<double>(amount) / shoppingBagSlots) : static_cast<double>(amount);
		}

		const TileItemVector* itemList = tile->getItemList();
		if ((static_cast<double>(itemList ? itemList->size() : 0) + (slotsNedeed - player->getFreeBackpackSlots())) > 30) {
			player->sendCancelMessage(RETURNVALUE_NOTENOUGHROOM);
			return;
		}
	}

	uint32_t buyPrice = 0;
	const auto &shopVector = getShopItemVector(player->getGUID());
	for (const ShopBlock &shopBlock : shopVector) {
		if (itemType.id == shopBlock.itemId && shopBlock.itemBuyPrice != 0) {
			buyPrice = shopBlock.itemBuyPrice;
		}
	}

	// 64-bit: buyPrice * amount overflows uint32_t for an expensive stackable at a large amount
	// (amount reaches 10000), and a wrapped-small total passed this gate. Bags are now folded into
	// the gold check too, and come from the same helper the authoritative check in
	// NpcFunctions::luaNpcSellItem uses, so the two gates can no longer disagree -- the old local
	// formula here also ignored the "ignore capacity" case completely.
	const uint64_t totalCost = static_cast<uint64_t>(buyPrice) * amount;
	const uint64_t bagsCost = calculateBagCost(itemType, amount, ignore, inBackpacks);

	if (getCurrency() == ITEM_GOLD_COIN && (player->getMoney() + player->getBankBalance()) < totalCost + bagsCost) {
		g_logger().error("[Npc::onPlayerBuyItem (getMoney)] - Player {} have a problem for buy item {} on shop for npc {}", player->getName(), itemId, getName());
		g_logger().debug("[Information] Player {} tried to buy item {} on shop for npc {}, at position {}", player->getName(), itemId, getName(), player->getPosition().toString());
		g_metrics().addCounter("balance_decrease", static_cast<double>(totalCost), { { "player", player->getName() }, { "context", "npc_purchase" } });
		return;
	} else if (getCurrency() != ITEM_GOLD_COIN && (player->getItemTypeCount(getCurrency()) < totalCost || ((player->getMoney() + player->getBankBalance()) < bagsCost))) {
		g_logger().error("[Npc::onPlayerBuyItem (getItemTypeCount)] - Player {} have a problem for buy item {} on shop for npc {}", player->getName(), itemId, getName());
		g_logger().debug("[Information] Player {} tried to buy item {} on shop for npc {}, at position {}", player->getName(), itemId, getName(), player->getPosition().toString());
		return;
	}

	// npc:onBuyItem(player, itemId, subType, amount, ignore, inBackpacks, totalCost)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.playerBuyEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(player);
		callback.pushNumber(itemId);
		callback.pushNumber(subType);
		callback.pushNumber(amount);
		callback.pushBoolean(ignore);
		callback.pushBoolean(inBackpacks);
		// CreatureCallback::pushNumber takes int32_t, so clamp rather than let a large purchase
		// wrap into a negative number on the Lua side.
		callback.pushNumber(static_cast<int32_t>(std::min<uint64_t>(totalCost, 0x7FFFFFFFULL)));
	}

	if (callback.persistLuaState()) {
		return;
	}
}

void Npc::onPlayerSellItem(const std::shared_ptr<Player> &player, uint16_t itemId, uint8_t subType, uint16_t amount, bool ignore) {
	uint64_t totalPrice = 0;
	onPlayerSellItem(player, itemId, subType, amount, ignore, totalPrice);
}

void Npc::onPlayerSellAllLoot(uint32_t playerId, uint16_t itemId, bool ignore, uint64_t totalPrice) {
	const auto &player = g_game().getPlayerByID(playerId);
	if (!player) {
		return;
	}

	if (itemId == ITEM_GOLD_POUCH) {
		const auto &owner = player->getShopOwner();
		if (!owner || owner.get() != this) {
			return;
		}

		const auto &container = player->getLootPouch();
		if (!container) {
			return;
		}

		const auto preSize = container->size();
		const uint64_t preTotal = totalPrice;

		const auto &shopVector = getShopItemVector(player->getGUID());

		// One definition of "sellable from this pouch", shared by the scan below and the
		// batch builder. It must match what onPlayerSellItem actually accepts -- including
		// the direct-parent requirement -- or the two disagree and the sale reports a
		// failure it cannot explain.
		const std::shared_ptr<Cylinder> pouchCylinder = container;
		const auto isSellableHere = [&](const std::shared_ptr<Item> &item) {
			if (!item) {
				return false;
			}
			uint32_t sellPriceCandidate = 0;
			for (const ShopBlock &shopBlock : shopVector) {
				if (item->getID() == shopBlock.itemId && shopBlock.itemSellPrice != 0) {
					sellPriceCandidate = shopBlock.itemSellPrice;
					break;
				}
			}
			if (sellPriceCandidate == 0) {
				return false;
			}
			if (item->getTier() > 0 || item->hasImbuements()) {
				return false;
			}
			if (const auto &child = item->getContainer()) {
				if (child->size() > 0) {
					return false;
				}
			}
			if (!item->hasMarketAttributes()) {
				return false;
			}
			// container->iterator() recurses to maxContainerDepth, but onPlayerSellItem only
			// accepts items whose DIRECT parent is the pouch. Without this test a bag nested
			// in the pouch fills the batch with items that are then all rejected, so nothing
			// sells and the sale blames bag space.
			if (item->getParent() != pouchCylinder) {
				return false;
			}
			return true;
		};

		bool hasSellable = false;
		for (ContainerIterator it = container->iterator(); it.hasNext(); it.advance()) {
			if (isSellableHere(*it)) {
				hasSellable = true;
				break;
			}
		}

		phmap::flat_hash_map<uint16_t, uint16_t> toSell;
		constexpr uint32_t MAX_BATCH_SIZE = 100;
		uint32_t processedCount = 0;
		bool hasMore = false;

		for (ContainerIterator it = container->iterator(); it.hasNext(); it.advance()) {
			const auto &item = *it;
			// Only queue what can actually be sold. Previously every item was queued, so a
			// run of unsellable items at the head of the pouch consumed the whole batch,
			// nothing sold, and the progress guard below then refused to reschedule -- the
			// sale could never step past the blockage.
			if (!isSellableHere(item)) {
				continue;
			}

			toSell[item->getID()] += item->getItemAmount();
			processedCount += item->isStackable() ? 1 : item->getItemAmount();

			if (processedCount >= MAX_BATCH_SIZE) {
				hasMore = true;
				break;
			}
		}

		// Open the managed-item batch window across this batch's removals.
		//
		// Every g_game().internalRemoveItem() below reaches Player::postRemoveNotification with
		// link == LINK_TOPPARENT, and without this mark that branch runs updateInventoryWeight()
		// + updateItemsLight() + sendInventoryIds() + sendStats() ONCE PER ITEM REMOVED.
		// sendInventoryIds is the 0xF5 packet (~820B), so emptying a full 60-page pouch (~1900
		// stacks) pushed well over a megabyte of inventory packets in ~3 seconds -- every byte of
		// it zlib-compressed on the dispatcher thread, since packetCompressionLevel is on -- and
		// the client dropped the connection.
		//
		// Batching the SALE was never the problem: MAX_BATCH_SIZE already caps each pass at 100
		// items and reschedules NPC_SELL_TICKS apart. The cost was per removal, inside the batch.
		//
		// markManagedItemActivity() is the same coalescing window looting already uses
		// (Game::internalCollectManagedItems marks it). postRemoveNotification then only sets
		// m_batchInventoryUpdateScheduled, and the work happens once in
		// executeBatchInventoryUpdate(). The window is 500ms and NPC_SELL_TICKS is 150ms, so
		// re-marking on every batch holds it open for the whole sale.
		player->markManagedItemActivity();

		for (const auto &[m_itemId, amount] : toSell) {
			onPlayerSellItem(player, m_itemId, 0, amount, ignore, totalPrice, container);
		}

		const auto postSize = container->size();
		const bool priceChanged = (totalPrice > preTotal);
		const bool sizeChanged = (postSize != preSize);
		const bool madeProgress = priceChanged || sizeChanged;

		if (hasMore && madeProgress) {
			g_dispatcher().scheduleEvent(
				NPC_SELL_TICKS,
				[this, playerId = player->getID(), itemId, ignore, totalPrice]() {
					const auto &seller = g_game().getPlayerByID(playerId);
					if (!seller) {
						return;
					}

					const auto &owner = seller->getShopOwner();
					if (!owner || owner.get() != this) {
						return;
					}
					onPlayerSellAllLoot(playerId, itemId, ignore, totalPrice);
				},
				__FUNCTION__
			);
			return;
		}

		auto ss = std::stringstream();
		if (!madeProgress) {
			if (totalPrice == 0) {
				if (preSize == 0) {
					ss << "You have no items in your loot pouch.";
					player->sendTextMessage(MESSAGE_FAILURE, ss.str());
				} else if (!hasSellable) {
					ss << "You have no sellable items in your loot pouch.";
					player->sendTextMessage(MESSAGE_FAILURE, ss.str());
				} else {
					if (getCurrency() == ITEM_GOLD_COIN && !g_configManager().getBoolean(AUTOBANK)) {
						ss << "You don't have enough space. Free up space in your bag.";
					} else {
						ss << "Some items in your loot pouch could not be sold.";
					}
					player->sendTextMessage(MESSAGE_FAILURE, ss.str());
				}
			} else {
				ss << "Sale stopped. Some items in your loot pouch could not be sold.";
				if (getCurrency() == ITEM_GOLD_COIN && !g_configManager().getBoolean(AUTOBANK)) {
					ss << " Make sure you have enough space in your bag.";
				}
				player->sendTextMessage(MESSAGE_ADMINISTRATOR, ss.str());
				ss.str("");
				ss.clear();
				ss << "You sold all of the items from your loot pouch for " << totalPrice << " gold.";
				player->sendTextMessage(MESSAGE_LOOK, ss.str());
			}
		} else {
			if (totalPrice == 0) {
				ss << "You have no items in your loot pouch.";
				player->sendTextMessage(MESSAGE_FAILURE, ss.str());
			} else {
				ss << "You sold all of the items from your loot pouch for " << totalPrice << " gold.";
				player->sendTextMessage(MESSAGE_LOOK, ss.str());
			}
		}

		// Flush the coalesced inventory/stats/container update here rather than waiting for the
		// next Player::onThink tick, so the gold this sale just credited shows up at once --
		// setBankBalance is a bare setter, sendStats is what actually tells the client. No-ops
		// when nothing was batched.
		player->executeBatchInventoryUpdate();

		// Refresh ONLY the pouch, and do it from the player's LIVE open-container list.
		//
		// This used to call openPlayerContainers(false). That function is the login restore
		// path: it rebuilds the client's container windows from each item's OPENCONTAINER
		// attribute, and that attribute is written in exactly one place --
		// IOLoginDataSave::savePlayerItems, which clears it and re-stamps it from
		// getOpenContainers() at SAVE time. Mid-session it is therefore a snapshot of whatever
		// was open at the last save, so emptying a pouch restored THAT layout: a player who had
		// the Store Inbox open when they last saved, and has since opened the loot pouch in the
		// same window, had the window flip back to "Your Store Inbox" on every single sale.
		// addContainer() also resets index to 0, so it threw away the page the player was on.
		//
		// onSendContainer walks the live openContainers instead: it resends the pouch on the cid
		// it is actually open at, keeps containerInfo.index, and touches no other window. If the
		// pouch is not open it sends nothing. The reason the old call passed false -- not
		// force-closing the player's depot, locker, corpse and ground-bag windows -- still holds,
		// because this closes nothing at all.
		player->onSendContainer(container);
	}
}

void Npc::onPlayerSellItem(const std::shared_ptr<Player> &player, uint16_t itemId, uint8_t subType, uint16_t amount, bool ignore, uint64_t &totalPrice, const std::shared_ptr<Cylinder> &parent /*= nullptr*/) {
	if (!player) {
		return;
	}
	if (itemId == ITEM_GOLD_POUCH) {
		g_dispatcher().scheduleEvent(
			SCHEDULER_MINTICKS, [this, playerId = player->getID(), itemId, ignore] { onPlayerSellAllLoot(playerId, itemId, ignore, 0); }, __FUNCTION__
		);
		return;
	}

	uint32_t sellPrice = 0;
	const ItemType &itemType = Item::items[itemId];
	const auto &shopVector = getShopItemVector(player->getGUID());
	for (const ShopBlock &shopBlock : shopVector) {
		if (itemType.id == shopBlock.itemId && shopBlock.itemSellPrice != 0) {
			sellPrice = shopBlock.itemSellPrice;
		}
	}
	if (sellPrice == 0) {
		return;
	}

	// Pre-check: compute how many items can be sold in this call (eligible) without removing yet
	uint32_t eligibleCount = 0;
	for (const auto &item : player->getInventoryItemsFromId(itemId, ignore)) {
		if (!item || item->getTier() > 0 || item->hasImbuements()) {
			continue;
		}
		if (const auto &container = item->getContainer()) {
			if (container->size() > 0) {
				continue;
			}
		}
		if (parent && item->getParent() != parent) {
			continue;
		}
		if (!item->hasMarketAttributes()) {
			continue;
		}
		eligibleCount += item->getItemCount();
		if (eligibleCount >= amount) {
			break;
		}
	}

	const uint32_t willRemove = std::min<uint32_t>(amount, eligibleCount);
	if (willRemove == 0) {
		// Nothing eligible: tiered, imbued, a non-empty container, or worn in an equipment slot.
		// This used to return in silence, so the client kept the row in the sell list and the player
		// read it as the NPC being broken. onPlayerSellAllLoot calls this once per item id with
		// parent set, so only the single-item path says anything -- otherwise emptying a loot pouch
		// would spam one line per unsellable stack.
		if (!parent) {
			player->sendTextMessage(MESSAGE_FAILURE, "You cannot sell tiered, imbued or equipped items.");
		}
		return;
	}

	// Capacity and backpack space check for gold payouts (when not using autobank)
	if (getCurrency() == ITEM_GOLD_COIN && !g_configManager().getBoolean(AUTOBANK)) {
		const uint64_t prospectiveTotal = static_cast<uint64_t>(sellPrice) * static_cast<uint64_t>(willRemove);
		uint32_t crystalCoins = static_cast<uint32_t>(prospectiveTotal / 10000);
		uint32_t remainder = static_cast<uint32_t>(prospectiveTotal % 10000);
		uint32_t platinumCoins = remainder / 100;
		uint32_t goldCoins = remainder % 100;

		// Number of stacks that will be created (each stack up to 100)
		auto stacksNeeded = static_cast<uint16_t>((crystalCoins + 99) / 100 + (platinumCoins + 99) / 100 + (goldCoins + 99) / 100);
		const uint16_t freeSlots = player->getFreeBackpackSlots();
		if (stacksNeeded > 0 && freeSlots < stacksNeeded) {
			player->sendCancelMessage(RETURNVALUE_NOTENOUGHROOM);
			return;
		}

		// Capacity check (approximate by coin unit weights)
		const uint32_t goldWeight = Item::items[ITEM_GOLD_COIN].weight;
		const uint32_t platWeight = Item::items[ITEM_PLATINUM_COIN].weight;
		const uint32_t crysWeight = Item::items[ITEM_CRYSTAL_COIN].weight;
		const uint64_t totalWeight = static_cast<uint64_t>(goldCoins) * goldWeight + static_cast<uint64_t>(platinumCoins) * platWeight + static_cast<uint64_t>(crystalCoins) * crysWeight;
		if (player->getFreeCapacity() < totalWeight) {
			player->sendCancelMessage(RETURNVALUE_NOTENOUGHCAPACITY);
			return;
		}
	}

	auto toRemove = amount;
	for (const auto &item : player->getInventoryItemsFromId(itemId, ignore)) {
		if (!item || item->getTier() > 0 || item->hasImbuements()) {
			continue;
		}

		if (const auto &container = item->getContainer()) {
			if (container->size() > 0) {
				player->sendTextMessage(MESSAGE_EVENT_ADVANCE, "You must empty the container before selling it.");
				continue;
			}
		}

		if (parent && item->getParent() != parent) {
			continue;
		}

		if (!item->hasMarketAttributes()) {
			continue;
		}

		auto removeCount = std::min<uint16_t>(toRemove, item->getItemCount());

		if (g_game().internalRemoveItem(item, removeCount) != RETURNVALUE_NOERROR) {
			g_logger().error("[Npc::onPlayerSellItem] - Player {} have a problem for sell item {} on shop for npc {}", player->getName(), item->getID(), getName());
			continue;
		}

		toRemove -= removeCount;
		if (toRemove == 0) {
			break;
		}
	}

	auto totalRemoved = amount - toRemove;
	if (totalRemoved == 0) {
		return;
	}

	auto totalCost = static_cast<uint64_t>(sellPrice * totalRemoved);
	g_logger().debug("[Npc::onPlayerSellItem] - Removing items from player {} amount {} of items with id {} on shop for npc {}", player->getName(), toRemove, itemId, getName());
	if (totalRemoved > 0 && totalCost > 0) {
		if (getCurrency() == ITEM_GOLD_COIN) {
			totalPrice += totalCost;
			player->setBankBalance(player->getBankBalance() + totalCost);
			g_metrics().addCounter("balance_increase", totalCost, { { "player", player->getName() }, { "context", "npc_sale" } });
		} else {
			const auto &newItem = Item::CreateItem(getCurrency(), totalCost);
			if (newItem) {
				g_game().internalPlayerAddItem(player, newItem, true);
			}
		}
	}

	// npc:onSellItem(player, itemId, subType, amount, ignore, itemName, totalCost)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.playerSellEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(player);
		callback.pushNumber(itemType.id);
		callback.pushNumber(subType);
		callback.pushNumber(totalRemoved);
		callback.pushBoolean(ignore);
		callback.pushString(itemType.name);
		callback.pushNumber(totalCost);
	}

	if (callback.persistLuaState()) {
		return;
	}
}

void Npc::onPlayerCheckItem(const std::shared_ptr<Player> &player, uint16_t itemId, uint8_t subType) {
	if (!player) {
		return;
	}

	// onPlayerCheckItem(self, player, itemId, subType)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.playerLookEvent)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(player);
		callback.pushNumber(itemId);
		callback.pushNumber(subType);
	}

	if (callback.persistLuaState()) {
		return;
	}
}

void Npc::onPlayerCloseChannel(const std::shared_ptr<Creature> &creature) {
	const auto &player = creature->getPlayer();
	if (!player) {
		return;
	}

	// onPlayerCloseChannel(npc, player)
	auto callback = CreatureCallback(npcType->info.scriptInterface, getNpc());
	if (callback.startScriptInterface(npcType->info.playerCloseChannel)) {
		callback.pushSpecificCreature(static_self_cast<Npc>());
		callback.pushCreature(player);
	}

	if (callback.persistLuaState()) {
		return;
	}

	removePlayerInteraction(player);
}

void Npc::onThinkYell(uint32_t interval) {
	if (npcType->info.yellSpeedTicks == 0) {
		return;
	}

	yellTicks += interval;
	if (yellTicks >= npcType->info.yellSpeedTicks) {
		yellTicks = 0;

		if (!npcType->info.voiceVector.empty() && (npcType->info.yellChance >= static_cast<uint32_t>(uniform_random(1, 100)))) {
			const uint32_t index = uniform_random(0, npcType->info.voiceVector.size() - 1);
			const auto &[text, yellText] = npcType->info.voiceVector[index];

			if (yellText) {
				g_game().internalCreatureSay(static_self_cast<Npc>(), TALKTYPE_YELL, text, false);
			} else {
				g_game().internalCreatureSay(static_self_cast<Npc>(), TALKTYPE_SAY, text, false);
			}
		}
	}
}

void Npc::onThinkWalk(uint32_t interval) {
	if (npcType->info.walkInterval == 0 || baseSpeed == 0) {
		return;
	}

	// If talking, no walking
	if (!playerInteractions.empty()) {
		walkTicks = 0;
		eventWalk = 0;
		return;
	}

	walkTicks += interval;
	if (walkTicks < npcType->info.walkInterval) {
		return;
	}

	if (Direction newDirection;
	    getRandomStep(newDirection)) {
		listWalkDir.emplace_back(newDirection);
		addEventWalk();
	}

	walkTicks = 0;
}

void Npc::onCreatureWalk() {
	Creature::onCreatureWalk();
	phmap::erase_if(playerSpectators, [this](const uint32_t playerId) {
		const auto &p = g_game().getPlayerByID(playerId);
		return !p || !this->canSee(p->getPosition());
	});
}

void Npc::onPlacedCreature() {
	loadPlayerSpectators();
}

void Npc::loadPlayerSpectators() {
	const auto &spec = Spectators().find<Player>(position, true);
	for (const auto &creature : spec) {
		if (!creature->getPlayer()->hasFlag(PlayerFlags_t::IgnoredByNpcs)) {
			playerSpectators.emplace(creature->getPlayer()->getID());
		}
	}
}

bool Npc::isInSpawnRange(const Position &pos) const {
	if (spawnNpc.expired()) {
		return true;
	}

	if (Npc::despawnRadius == 0) {
		return true;
	}

	if (!SpawnsNpc::isInZone(masterPos, Npc::despawnRadius, pos)) {
		return false;
	}

	if (Npc::despawnRange == 0) {
		return true;
	}

	if (Position::getDistanceZ(pos, masterPos) > Npc::despawnRange) {
		return false;
	}

	return true;
}

void Npc::setPlayerInteraction(uint32_t playerId, uint16_t topicId /*= 0*/) {
	const auto &creature = g_game().getCreatureByID(playerId);
	if (!creature) {
		return;
	}

	const bool isNewInteraction = playerInteractionsOrder.empty() || std::ranges::find(playerInteractionsOrder, playerId) == playerInteractionsOrder.end();
	if (isNewInteraction) {
		playerInteractionsOrder.emplace_back(playerId);
		turnToCreature(creature);

		// Send dialog options when player starts a new conversation with the NPC
		if (const auto &player = creature->getPlayer()) {
			sendDialogOptions(player);
		}
	}

	playerInteractions[playerId] = topicId;
}

void Npc::removePlayerInteraction(const std::shared_ptr<Player> &player) {
	auto view = std::ranges::remove(playerInteractionsOrder, player->getID());
	playerInteractionsOrder.erase(view.begin(), view.end());
	if (playerInteractions.contains(player->getID())) {
		playerInteractions.erase(player->getID());
		player->closeShopWindow();
		sendDialogOptions(player, 0);
	}

	if (!playerInteractionsOrder.empty()) {
		if (const auto &creature = g_game().getCreatureByID(playerInteractionsOrder.back())) {
			turnToCreature(creature);
		}
	}
}

void Npc::resetPlayerInteractions() {
	playerInteractions.clear();
}

bool Npc::canWalkTo(const Position &fromPos, Direction dir) {
	if (npcType->info.walkRadius == 0) {
		return false;
	}

	const Position toPos = getNextPosition(dir, fromPos);
	if (!SpawnsNpc::isInZone(masterPos, npcType->info.walkRadius, toPos)) {
		return false;
	}

	const auto &toTile = g_game().map.getTile(toPos);
	if (!toTile || toTile->queryAdd(0, getNpc(), 1, 0) != RETURNVALUE_NOERROR) {
		return false;
	}

	if (g_game().isSwimmingPool(nullptr, getTile(), false) != g_game().isSwimmingPool(nullptr, toTile, false)) {
		return false;
	}

	if (!floorChange && (toTile->hasFlag(TILESTATE_FLOORCHANGE) || toTile->getTeleportItem())) {
		return false;
	}

	if (!ignoreHeight && toTile->hasHeight(1)) {
		return false;
	}

	return true;
}

bool Npc::getNextStep(Direction &nextDirection, uint32_t &flags) {
	return Creature::getNextStep(nextDirection, flags);
}

bool Npc::getRandomStep(Direction &moveDirection) {
	std::array<Direction, 4> dirList;
	size_t directions = static_cast<size_t>(-1);

	const Position &creaturePos = getPosition();
	if (canWalkTo(creaturePos, Direction::DIRECTION_NORTH)) {
		dirList[++directions] = Direction::DIRECTION_NORTH;
	}

	if (canWalkTo(creaturePos, Direction::DIRECTION_SOUTH)) {
		dirList[++directions] = Direction::DIRECTION_SOUTH;
	}

	if (canWalkTo(creaturePos, Direction::DIRECTION_EAST)) {
		dirList[++directions] = Direction::DIRECTION_EAST;
	}

	if (canWalkTo(creaturePos, Direction::DIRECTION_WEST)) {
		dirList[++directions] = Direction::DIRECTION_WEST;
	}

	if (directions <= 4) {
		moveDirection = dirList[uniform_random(0, directions)];
		return true;
	}
	return false;
}

void Npc::setNormalCreatureLight() {
	internalLight = npcType->info.light;
}

bool Npc::isShopPlayer(uint32_t playerGUID) const {
	return shopPlayers.contains(playerGUID);
}

void Npc::addShopPlayer(uint32_t playerGUID, const std::vector<ShopBlock> &shopItems) {
	shopPlayers.try_emplace(playerGUID, shopItems);
}

void Npc::removeShopPlayer(uint32_t playerGUID) {
	shopPlayers.erase(playerGUID);
}

void Npc::closeAllShopWindows() {
	std::vector<uint32_t> guids;
	guids.reserve(shopPlayers.size());
	for (const auto &it : shopPlayers) {
		guids.push_back(it.first);
	}

	for (const auto &guid : guids) {
		const auto &player = g_game().getPlayerByGUID(guid);
		if (player) {
			player->closeShopWindow();
		}
	}

	shopPlayers.clear();
}

void Npc::sendDialogOptions(const std::shared_ptr<Player> &player, uint8_t conversationId) const {
	if (!player) {
		return;
	}

	/*
	    0 = "trade"
	    1 = "trade potions" // ??
	    2 = "trade equips" // ??
	    3 = "passage"
	    4 = "deposit all"
	    5 = "withdraw"
	    6 = "balance"
	    7 = "yes"
	    8 = "no"
	    9 = "bye"
	*/

	NpcDialogOptions dialogOptions;
	dialogOptions.conversationId = conversationId;
	dialogOptions.npcId = id;

	if (conversationId == 0) {
		player->sendNpcDialogOptions(dialogOptions);
		return;
	}

	const auto &sourceOptions = npcType->info.dialogOptions;

	bool hasYes = false, hasNo = false, hasBye = false, hasTrade = false;
	bool hasBankOptions = false, hasPassage = false;

	for (const auto &opt : sourceOptions) {
		if (opt.optionId == 7 || opt.optionText == "yes") {
			hasYes = true;
		}

		if (opt.optionId == 8 || opt.optionText == "no") {
			hasNo = true;
		}

		if (opt.optionId == 9 || opt.optionText == "bye") {
			hasBye = true;
		}

		if (opt.optionId == 0 || opt.optionText == "trade") {
			hasTrade = true;
		}

		if (opt.optionId == 3 || opt.optionText == "passage") {
			hasPassage = true;
		}

		if (opt.optionText == "withdraw" || opt.optionText == "deposit all" || opt.optionText == "balance") {
			hasBankOptions = true;
		}
	}

	size_t extraOptions = !hasYes + !hasNo + !hasBye;

	const bool needsTrade = !hasTrade && !hasBankOptions && (npcType->info.speechBubble == SPEECHBUBBLE_TRADE || npcType->info.speechBubble == SPEECHBUBBLE_QUESTTRADER);
	if (needsTrade) {
		extraOptions++;
	}

	const bool needsPassage = !hasPassage && npcType->info.speechBubble == SPEECHBUBBLE_TRAVELER;
	if (needsPassage) {
		extraOptions++;
	}

	dialogOptions.options.reserve(sourceOptions.size() + extraOptions);

	if (!hasYes) {
		dialogOptions.options.push_back({ 7, "yes" });
	}

	if (!hasNo) {
		dialogOptions.options.push_back({ 8, "no" });
	}

	if (!hasBye) {
		dialogOptions.options.push_back({ 9, "bye" });
	}

	if (needsTrade) {
		dialogOptions.options.push_back({ 0, "trade" });
	}

	if (needsPassage) {
		dialogOptions.options.push_back({ 3, "passage" });
	}

	// Add the rest of the source options
	for (const auto &opt : sourceOptions) {
		dialogOptions.options.push_back(opt);
	}

	player->sendNpcDialogOptions(dialogOptions);
}

void Npc::handlePlayerMove(const std::shared_ptr<Player> &player, const Position &newPos) {
	if (!canInteract(newPos)) {
		onPlayerCloseChannel(player);
	} else if (canInteract(newPos) && !playerInteractionsOrder.empty() && playerInteractionsOrder.back() == player->getID()) {
		turnToCreature(player);
	}

	if (canSee(newPos)) {
		onPlayerAppear(player);
	} else {
		onPlayerDisappear(player);
	}
}
