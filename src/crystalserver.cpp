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

#include "crystalserver.hpp"

#include "core.hpp"
#include "config/configmanager.hpp"
#include "creatures/monsters/monsters.hpp"
#include "creatures/npcs/npcs.hpp"
#include "creatures/players/daily_reward/daily_reward.hpp"
#include "creatures/players/grouping/familiars.hpp"
#include "creatures/players/imbuements/imbuements.hpp"
#include "creatures/players/proficiencies/proficiencies.hpp"
#include "creatures/players/storages/storages.hpp"
#include "database/databasemanager.hpp"
#include "declarations.hpp"
#include "game/game.hpp"
#include "game/scheduling/dispatcher.hpp"
#include "game/scheduling/events_scheduler.hpp"
#include "game/zones/zone.hpp"
#include "io/io_bosstiary.hpp"
#include "io/iomarket.hpp"
#include "io/ioprey.hpp"
#include "io/iobountytasks.hpp"
#include "io/ioweeklytasks.hpp"
#include "lib/thread/thread_pool.hpp"
#include "lua/creature/events.hpp"
#include "lua/modules/modules.hpp"
#include "lua/scripts/lua_environment.hpp"
#include "lua/scripts/scripts.hpp"
#include "server/network/protocol/protocollogin.hpp"
#include "server/network/protocol/protocolstatus.hpp"
#include "server/network/webhook/webhook.hpp"
#include "creatures/players/vocations/vocation.hpp"

#include <cstdio>
#include <spdlog/spdlog.h>

CrystalServer::CrystalServer(
	Logger &logger,
	RSA &rsa,
	ServiceManager &serviceManager
) :
	logger(logger),
	rsa(rsa),
	serviceManager(serviceManager) {
	logInfos();
	toggleForceCloseButton();
	g_game().setGameState(GAME_STATE_STARTUP);
	std::set_new_handler(badAllocationHandler);
	srand(static_cast<unsigned int>(OTSYS_TIME()));

	g_dispatcher().init();

#ifdef _WIN32
	SetConsoleTitleA(SOFTWARE_NAME);
#endif
}

int CrystalServer::run() {
	g_dispatcher().addEvent(
		[this] {
			try {
				loadConfigLua();

				logger.info("Server protocol: {}.{:02d}{}", CLIENT_VERSION_UPPER, CLIENT_VERSION_LOWER, g_configManager().getBoolean(OLD_PROTOCOL) ? " and 10x allowed!" : "");
#ifdef FEATURE_METRICS
				metrics::Options metricsOptions;
				metricsOptions.enablePrometheusExporter = g_configManager().getBoolean(METRICS_ENABLE_PROMETHEUS);
				if (metricsOptions.enablePrometheusExporter) {
					metricsOptions.prometheusOptions.url = g_configManager().getString(METRICS_PROMETHEUS_ADDRESS);
				}
				metricsOptions.enableOStreamExporter = g_configManager().getBoolean(METRICS_ENABLE_OSTREAM);
				if (metricsOptions.enableOStreamExporter) {
					metricsOptions.ostreamOptions.export_interval_millis = std::chrono::milliseconds(g_configManager().getNumber(METRICS_OSTREAM_INTERVAL));
				}
				g_metrics().init(metricsOptions);
#endif
				rsa.start();
				initializeDatabase();
				loadModules();
				setWorldType();
				loadMaps();

				logger.info("Initializing gamestate...");
				g_game().setGameState(GAME_STATE_INIT);

				setupHousesRent();
				g_game().transferHouseItemsToDepot();

				IOMarket::checkExpiredOffers();
				IOMarket::getInstance().updateStatistics();

				g_ioweeklytasks().initializeShopOffers(); // Winter Update 2025 - Task Board Shop (after mounts/outfits are loaded)
				g_ioweeklytasks().initializeDeliveryItems(); // Winter Update 2025 - Load delivery items from Lua
				g_ioweeklytasks().initializeResetTimestamp(); // Winter Update 2025 - Calculate global weekly reset timestamp
				g_ioweeklytasks().checkWeeklyResetOnStartup(); // Winter Update 2025 - Mark players for reward distribution if reset day

				logger.info("Loaded all modules, server starting up...");

#ifndef _WIN32
				if (getuid() == 0 || geteuid() == 0) {
					logger.warn("{} has been executed as root user, please consider running it as a normal user", SOFTWARE_NAME);
				}
#endif

				g_game().start(&serviceManager);

				if (g_configManager().getBoolean(TOGGLE_MAINTAIN_MODE)) {
					g_game().setGameState(GAME_STATE_CLOSED);
					g_logger().warn("Initialized in maintain mode!");
					g_webhook().sendMessage(":yellow_square: Server is now **online** _(access restricted to staff)_");
				} else {
					g_game().setGameState(GAME_STATE_NORMAL);
					g_webhook().sendMessage(":green_circle: Server is now **online**");
				}

				loaderStatus = LoaderStatus::LOADED;
			} catch (FailedToInitializeCrystalServer &err) {
				loaderStatus = LoaderStatus::FAILED;
				logger.error(err.what());

				logger.error("The program will close after pressing the enter key...");

				if (isatty(STDIN_FILENO)) {
					getchar();
				}
			}

			loaderStatus.notify_one();
		},
		__FUNCTION__
	);

	loaderStatus.wait(LoaderStatus::LOADING);

	if (loaderStatus == LoaderStatus::FAILED || !serviceManager.is_running()) {
		logger.error("No services running. The server is NOT online!");
		shutdown();
		return EXIT_FAILURE;
	}

	logger.info("{} {}", g_configManager().getString(SERVER_NAME), "server online!");
	g_logger().setLevel(g_configManager().getString(LOGLEVEL));

	serviceManager.run();

	shutdown();
	return EXIT_SUCCESS;
}

void CrystalServer::setWorldType() {
	const std::string worldType = asLowerCaseString(g_configManager().getString(WORLD_TYPE));
	if (worldType == "open" || worldType == "2" || worldType == "openpvp" || worldType == "pvp" || worldType == "normal") {
		g_game().setWorldType(WORLDTYPE_OPEN);
	} else if (worldType == "optional" || worldType == "1" || worldType == "optionalpvp" || worldType == "safe" || worldType == "nopvp" || worldType == "no-pvp" || worldType == "secure") {
		g_game().setWorldType(WORLDTYPE_OPTIONAL);
	} else if (worldType == "hardcore" || worldType == "3" || worldType == "hardcorepvp" || worldType == "war" || worldType == "pvp-enforced" || worldType == "enforced") {
		g_game().setWorldType(WORLDTYPE_HARDCORE);
	} else {
		throw FailedToInitializeCrystalServer(
			fmt::format(
				"Unknown world type: {}, valid world types are: open, optional and hardcore",
				g_configManager().getString(WORLD_TYPE)
			)
		);
	}

	logger.info("World type set as {}", asUpperCaseString(worldType));
}

void CrystalServer::loadMaps() const {
	try {
		g_game().loadMainMap(g_configManager().getString(MAP_NAME));

		// If "mapCustomEnabled" is true on config.lua, then load the custom map
		if (g_configManager().getBoolean(TOGGLE_MAP_CUSTOM)) {
			g_game().loadCustomMaps(g_configManager().getString(DATA_DIRECTORY) + "/world/custom/");
		}
		Zone::refreshAll();
	} catch (const std::exception &err) {
		throw FailedToInitializeCrystalServer(err.what());
	}
}

void CrystalServer::setupHousesRent() {
	RentPeriod_t rentPeriod;
	std::string strRentPeriod = asLowerCaseString(g_configManager().getString(HOUSE_RENT_PERIOD));

	if (strRentPeriod == "yearly") {
		rentPeriod = RENTPERIOD_YEARLY;
	} else if (strRentPeriod == "weekly") {
		rentPeriod = RENTPERIOD_WEEKLY;
	} else if (strRentPeriod == "monthly") {
		rentPeriod = RENTPERIOD_MONTHLY;
	} else if (strRentPeriod == "daily") {
		rentPeriod = RENTPERIOD_DAILY;
	} else {
		rentPeriod = RENTPERIOD_NEVER;
	}

	g_game().map.houses.payHouses(rentPeriod);
}

void CrystalServer::logInfos() {
#if defined(GIT_RETRIEVED_STATE) && GIT_RETRIEVED_STATE
	logger.debug("{} - Version [{}] dated [{}]", SOFTWARE_NAME, SOFTWARE_VERSION, GIT_COMMIT_DATE_ISO8601);
	#if GIT_IS_DIRTY
	logger.debug("DIRTY - NOT OFFICIAL RELEASE");
	#endif
#else
	logger.info("{} - Version {}", SOFTWARE_NAME, SOFTWARE_VERSION);
#endif

	logger.debug("Compiled with {}, on {} {}, for platform {}", getCompiler(), __DATE__, __TIME__, getPlatform());

#if defined(LUAJIT_VERSION)
	logger.debug("Linked with {} for Lua support", LUAJIT_VERSION);
#endif

	logger.info("Game Update: {}", GAME_UPDATE);
	logger.info("Visit our GitHub:  https://github.com/zimbadev/crystalserver");
}

/**
 *It is preferable to keep the close button off as it closes the server without saving (this can cause the player to lose items from houses and others informations, since windows automatically closes the process in five seconds, when forcing the close)
 * Choose to use "CTROL + C" or "CTROL + BREAK" for security close
 * To activate/deactivate window;
 * \param MF_GRAYED Disable the "x" (force close) button
 * \param MF_ENABLED Enable the "x" (force close) button
 */
void CrystalServer::toggleForceCloseButton() {
#ifdef OS_WINDOWS
	const HWND hwnd = GetConsoleWindow();
	const HMENU hmenu = GetSystemMenu(hwnd, FALSE);
	EnableMenuItem(hmenu, SC_CLOSE, MF_GRAYED);
#endif
}

void CrystalServer::badAllocationHandler() {
	// Use functions that only use stack allocation
	g_logger().error("Allocation failed, server out of memory, "
	                 "decrease the size of your map or compile in 64 bits mode");

	if (isatty(STDIN_FILENO)) {
		getchar();
	}

	shutdown();
	exit(-1);
}

std::string CrystalServer::getPlatform() {
#if defined(__amd64__) || defined(_M_X64)
	return "x64";
#elif defined(__i386__) || defined(_M_IX86) || defined(_X86_)
	return "x86";
#elif defined(__arm__)
	return "ARM";
#else
	return "unknown";
#endif
}

std::string CrystalServer::getCompiler() {
	std::string compiler;
#if defined(__clang__)
	return compiler = fmt::format("Clang++ {}.{}.{}", __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(_MSC_VER)
	return compiler = fmt::format("Microsoft Visual Studio {}", _MSC_VER);
#elif defined(__GNUC__)
	return compiler = fmt::format("G++ {}.{}.{}", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#else
	return compiler = "unknown";
#endif
}

void CrystalServer::loadConfigLua() {
	std::string configName = "config.lua";
	// Check if config or config.dist exist
	std::ifstream c_test("./" + configName);
	if (!c_test.is_open()) {
		std::ifstream config_lua_dist(configName + ".dist");
		if (config_lua_dist.is_open()) {
			logger.info("Copying {}.dist to {}", configName, configName);
			std::ofstream config_lua(configName);
			config_lua << config_lua_dist.rdbuf();
			config_lua.close();
			config_lua_dist.close();
		}
	} else {
		c_test.close();
	}

	g_configManager().setConfigFileLua(configName);

	modulesLoadHelper(g_configManager().load(), g_configManager().getConfigFileLua());

#ifdef _WIN32
	const std::string &defaultPriority = g_configManager().getString(DEFAULT_PRIORITY);
	if (strcasecmp(defaultPriority.c_str(), "high") == 0) {
		SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
	} else if (strcasecmp(defaultPriority.c_str(), "above-normal") == 0) {
		SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
	}
#endif
}

void CrystalServer::initializeDatabase() {
	logger.info("Establishing database connection... ");
	if (!Database::getInstance().connect()) {
		throw FailedToInitializeCrystalServer("Failed to connect to database!");
	}
	logger.debug("MySQL Version: {}", Database::getClientVersion());

	logger.debug("Running database manager...");
	if (!DatabaseManager::isDatabaseSetup()) {
		throw FailedToInitializeCrystalServer(fmt::format(
			"The database you have specified in {} is empty, please import the schema.sql to your database.",
			g_configManager().getConfigFileLua()
		));
	}

	DatabaseManager::updateDatabase();

	if (g_configManager().getBoolean(OPTIMIZE_DATABASE)
	    && !DatabaseManager::optimizeTables()) {
		logger.debug("No tables were optimized");
	}
	g_logger().info("Database connection established!");
}

void CrystalServer::loadModules() {
	logger.debug("Initializing lua environment...");
	if (!g_luaEnvironment().getLuaState()) {
		g_luaEnvironment().initState();
	}

	auto coreFolder = g_configManager().getString(CORE_DIRECTORY);
	// Load appearances.dat first
	modulesLoadHelper((g_game().loadAppearanceProtobuf(coreFolder + "/items/appearances.dat") == ERROR_NONE), "appearances.dat");

	// Load XML folder dependencies (order matters)
	modulesLoadHelper(g_vocations().loadFromXml(), "XML/vocations.xml");
	// Clear rates and the eventscheduler KV flags before parsing: nothing else calls
	// reset(), so a stale forge-chance / double-bestiary / double-bosstiary /
	// fast-exercise / boss-cooldown row would survive in kv_store and keep applying
	// long after the event window closed.
	g_eventsScheduler().reset();
	modulesLoadHelper(g_eventsScheduler().loadScheduleEventFromXml(), "XML/events.xml");
	modulesLoadHelper(g_eventsScheduler().loadScheduleEventFromJson(), "json/eventscheduler/events.json");
	modulesLoadHelper(Outfits::getInstance().loadFromXml(), "XML/outfits.xml");
	modulesLoadHelper(Familiars::getInstance().loadFromXml(), "XML/familiars.xml");
	modulesLoadHelper(g_imbuements().loadFromXml(), "XML/imbuements.xml");
	modulesLoadHelper(g_proficiencies().loadFromJson(), "json/proficiencies.json");
	modulesLoadHelper(g_storages().loadFromXML(), "XML/storages.xml");
	modulesLoadHelper(g_dailyRewards().loadFromXml(), "XML/dailyrewards.xml");

	modulesLoadHelper(Item::items.loadFromXml(), "items.xml");

	const auto datapackFolder = g_configManager().getString(DATA_DIRECTORY);
	logger.debug("Loading core scripts on folder: {}/", coreFolder);
	// Load first core Lua libs
	modulesLoadHelper((g_luaEnvironment().loadFile(coreFolder + "/core.lua", "core.lua") == 0), "core.lua");
	modulesLoadHelper(g_scripts().loadScripts(coreFolder + "/scripts/lib", true, false), coreFolder + "/scripts/libs");
	modulesLoadHelper(g_scripts().loadScripts(coreFolder + "/scripts", false, false), coreFolder + "/scripts");
	modulesLoadHelper((g_npcs().load(true, false)), "npclib");

	modulesLoadHelper(g_events().loadFromXml(), "events/events.xml");
	modulesLoadHelper(g_modules().loadFromXml(), "modules/modules.xml");

	logger.info("Using datapack folder in: {}/", datapackFolder);
	modulesLoadHelper(g_scripts().loadScripts(datapackFolder + "/scripts/lib", true, false), datapackFolder + "/scripts/libs");

	// Load scripts
	modulesLoadHelper(g_scripts().loadScripts(datapackFolder + "/scripts", false, false), datapackFolder + "/scripts");

	// Load monsters. The flag keeps the monster files' own monster.events out of the record of
	// script-attached events that reloads restore (Monsters::recordScriptEvent).
	g_monsters().setLoadingMonsterFiles(true);
	const bool monstersLoaded = g_scripts().loadScripts(datapackFolder + "/monster", false, false);
	g_monsters().setLoadingMonsterFiles(false);
	modulesLoadHelper(monstersLoaded, datapackFolder + "/monster");
	modulesLoadHelper((g_npcs().load(false, true)), "npc");

	g_game().loadBoostedCreature();
	g_ioBosstiary().loadBoostedBoss();
	g_ioprey().initializeTaskHuntOptions();
	g_game().logCyclopediaStats();
	g_game().loadSpecialTiles();
}

void CrystalServer::modulesLoadHelper(bool loaded, std::string moduleName) {
	logger.debug("Loading {}", moduleName);
	if (!loaded) {
		throw FailedToInitializeCrystalServer(fmt::format("Cannot load: {}", moduleName));
	}
}

void CrystalServer::shutdown() {
	// Every step of the final teardown is marked, because none of them logged anything:
	// a stall anywhere in this function looked identical from the outside, which is how the
	// 03:00 restart could hang "while closing the threads" with no output at all.
	//
	// Worth knowing while reading these: g_dispatcher().shutdown() only notify_all()s the
	// condition variable. It does NOT stop the dispatcher loop, which keeps running game
	// events (checkCreatures, decay, spawns) until ThreadPool::shutdown() sets stopped.
	g_logger().info("Final shutdown: database backup...");
	g_database().createDatabaseBackup(true); // returns at once unless mysqlDatabaseBackup is on

	g_logger().info("Final shutdown: waking the dispatcher...");
	g_dispatcher().shutdown();

	g_logger().info("Final shutdown: metrics...");
	g_metrics().shutdown();

	// Logs "Shutting down thread pool..." then "Thread pool shutdown complete." around
	// pool.reset(), which waits for every pool task to finish and joins the threads.
	inject<ThreadPool>().shutdown();

	g_logger().info("Final shutdown: exiting process.");

	// std::_Exit, NOT std::exit. Confirmed by the 2027-01-02 03:00 restart: the last line in
	// the log was "Final shutdown: exiting process." and the process then sat at high CPU,
	// so the hang was inside std::exit(0) itself - the static destruction of every DI
	// singleton.
	//
	// boost::di keeps each singleton as a function-local static, so they are destroyed in
	// REVERSE order of first use. Game and the Dispatcher are created in CrystalServer's
	// constructor and LuaEnvironment in loadModules(), while Decay is first used when items
	// start decaying during map load - so Decay is destroyed BEFORE all of them. Whatever
	// those later-destroyed singletons still own then calls back into a dead Decay:
	// Player::~Player() runs item->stopDecaying() on every inventory item, which reaches
	// g_decay().stopDecay() -> a scoped_lock on a destroyed std::mutex and find() on a
	// destroyed std::map. That is undefined behaviour, and walking a freed red-black tree is
	// as likely to loop forever as to crash: silent, CPU-bound, and dependent on which Player
	// objects are still alive at exit (pending dispatcher tasks, Lua references, dead-screen
	// players) - i.e. on what players did during the day.
	// data/scripts/globalevents/decay_shutdown_fix.lua documents the crashing form of the
	// same problem and only covers inventories it can reach through onLogout / onSave.
	//
	// None of that teardown does anything useful. Everything is persisted before this point
	// (SaveManager::saveAll: players, guilds, houses, kv_store), KVStore/KVSQL have no
	// destructor and save nothing on the way out, and the OS reclaims the memory and closes
	// the sockets and MySQL connections by itself. So flush the logs and leave without
	// running a single static destructor. _Exit skips atexit handlers and static destructors
	// and, unlike exit, does not flush stdio buffers - hence the explicit flushes first.
	spdlog::apply_all([](const std::shared_ptr<spdlog::logger> &spdLogger) {
		spdLogger->flush();
	});
	std::fflush(nullptr);
	std::_Exit(0);
}
