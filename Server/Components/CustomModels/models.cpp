/*
 *  This Source Code Form is subject to the terms of the Mozilla Public License,
 *  v. 2.0. If a copy of the MPL was not distributed with this file, You can
 *  obtain one at http://mozilla.org/MPL/2.0/.
 *
 *  The original code is copyright (c) 2022, open.mp team and contributors.
 */

#include <Impl/pool_impl.hpp>
#include <Server/Components/CustomModels/custommodels.hpp>
#include <sdk.hpp>
#include <netcode.hpp>
#include <httplib.h>
#include <ghc/filesystem.hpp>
#include <Server/Components/Actors/actors.hpp>
#include <Server/Components/Vehicles/vehicles.hpp>
#include "crc32.hpp"
#include "lazy_skins.hpp"
#include <regex>
#include <shared_mutex>
#include <algorithm>
#include <cctype>
#include "utils.hpp"

static auto rAddCharModel = std::regex(R"(AddCharModel\s*\(\s*(\d+)\s*,\s*(\d+)\s*,\s*\"(.+)\"\s*,\s*\"(.+)\"\s*\)\s*;*)");
static auto rAddCustomVehicle = std::regex(R"(AddCustomVehicle\s*\(\s*(\d+)\s*,\s*(\d+)\s*,\s*\"(.+)\"\s*,\s*\"(.+)\"\s*\)\s*;*)");
static auto rAddSimpleModel = std::regex(R"(AddSimpleModel\s*\(\s*(-?\d+)\s*,\s*(\d+)\s*,\s*(-\d+)\s*,\s*\"(.+)\"\s*,\s*\"(.+)\"\s*\)\s*;*)");
static auto rAddSimpleModelTimed = std::regex(R"(AddSimpleModelTimed\s*\(\s*(-?\d+)\s*,\s*(\d+)\s*,\s*(-\d+)\s*,\s*\"(.+)\"\s*,\s*\"(.+)\"\s*,\s*(\d+)\s*,\s*(\d+)\s*\)\s*;*)");
static auto rUri = std::regex("[A-Za-z0-9-._~:/?#\\[\\]@!$&'()*+,;=]+"); // very loose interpretation of rfc3986

using namespace Impl;

struct ModelFile
{
	String name;
	uint32_t checksum;
	size_t size;

	ModelFile(StringView modelsPath, StringView fileName)
		: name(fileName)
		, size(GetFileCRC32Checksum(String(modelsPath) + "/" + String(fileName), checksum))
	{
	}
};

class ModelInfo final
{
private:
	ModelType type_;
	int32_t baseId_;
	int32_t newId_;
	ModelFile dff_;
	ModelFile txd_;
	int32_t worldId_;
	uint8_t timeOn_;
	uint8_t timeOff_;

public:
	ModelInfo(ModelType type, int32_t id, int32_t baseId, ModelFile dff, ModelFile txd, int32_t worldId, uint8_t timeOn, uint8_t timeOff)
		: type_(type)
		, baseId_(baseId)
		, newId_(id)
		, dff_(dff)
		, txd_(txd)
		, worldId_(worldId)
		, timeOn_(timeOn)
		, timeOff_(timeOff)
	{
	}

	const ModelFile& getTXD() { return txd_; }
	const ModelFile& getDFF() { return dff_; }

	void write(NetCode::RPC::ModelRequest& modelInfo) const
	{
		modelInfo.type = static_cast<uint8_t>(type_);
		modelInfo.virtualWorld = worldId_;
		modelInfo.baseId = baseId_;
		modelInfo.newId = newId_;
		modelInfo.dffChecksum = dff_.checksum;
		modelInfo.txdChecksum = txd_.checksum;
		modelInfo.dffSize = dff_.size;
		modelInfo.txdSize = txd_.size;
		modelInfo.timeOn = timeOn_;
		modelInfo.timeOff = timeOff_;
	}

	const int32_t getId() const { return newId_; }
	ModelType getType() const { return type_; }
	int32_t getBaseId() const { return baseId_; }
};

class WebServer
{
private:
	httplib::Server svr;
	std::thread thread;

	String address_ = "";
	uint16_t port_ = 0;

	String url = "";

	FlatHashMap<uint32_t, uint16_t> allowedIPs_;
	std::shared_mutex mutex_;

public:
	WebServer(ICore* core, StringView modelsPath, StringView bind, uint16_t port, StringView publicAddr, uint16_t threadsCount)
		: port_(port)
	{

		if (!bind.empty())
		{
			address_ = String(bind.data());
			url = "http://" + (publicAddr.empty() ? address_ : String(publicAddr.data())) + ':' + std::to_string(port) + '/';

			if (!publicAddr.empty())
			{
				core->logLn(LogLevel::Message, "Using public address %.*s:%d (local: %.*s:%d)", PRINT_VIEW(publicAddr), port, PRINT_VIEW(address_), port);
			}
			else
			{
				core->logLn(LogLevel::Warning, "No public address provided. If your public address differs from bind one please provide it in server config.");
			}
		}
		else
		{
			address_ = "127.0.0.1";
			url = "http://127.0.0.1:" + std::to_string(port) + '/';

			core->logLn(LogLevel::Warning, "No bind address provided. Attempting to start webserver on 127.0.0.1:%d", port);
		}

		svr.new_task_queue = [threadsCount]
		{
			return new httplib::ThreadPool(threadsCount);
		};

		svr.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res)
			{
				auto isModelFile = [](StringView path)
				{
					auto hasExtension = [path](StringView ext)
					{
						auto equalsIgnoreCase = [](unsigned char a, unsigned char b)
						{
							return a == std::tolower(b);
						};

						return path.size() > ext.size() && std::equal(ext.begin(), ext.end(), path.end() - ext.size(), equalsIgnoreCase);
					};

					return hasExtension(".dff") || hasExtension(".txd");
				};

				if (req.method != "GET" || !req.has_header("User-Agent") || req.get_header_value("User-Agent") != "SAMP/0.3" || !isModelFile(req.path))
				{
					res.status = 401;
					return httplib::Server::HandlerResponse::Handled;
				}

				// TODO: Add IPv6 support.
				if (req.sockaddr.ss_family != AF_INET)
				{
					res.status = 401;
					return httplib::Server::HandlerResponse::Handled;
				}

				auto ip = reinterpret_cast<const struct sockaddr_in*>(&req.sockaddr)->sin_addr.s_addr;
				std::shared_lock<std::shared_mutex> lock(mutex_);
				if (allowedIPs_.find(ip) == allowedIPs_.end())
				{
					res.status = 401;
					return httplib::Server::HandlerResponse::Handled;
				}

				return httplib::Server::HandlerResponse::Unhandled;
			});

		if (!svr.set_mount_point("/", modelsPath.data()))
		{
			core->logLn(LogLevel::Error, "Failed to start webserver: Unable to mount models path (%.*s).", PRINT_VIEW(modelsPath));
			return;
		}

		if (address_.find(':') != String::npos)
		{
			core->logLn(LogLevel::Error, "Failed to start webserver: Only IPv4 bind addresses are supported (%.*s).", PRINT_VIEW(address_));
			return;
		}

		svr.set_address_family(AF_INET);
		if (!svr.bind_to_port(address_.c_str(), port_))
		{
			core->logLn(LogLevel::Error, "Failed to start webserver: Unable to bind to %.*s:%d.", PRINT_VIEW(address_), port_);
			return;
		}

		thread = std::thread(&WebServer::run, this);
		svr.wait_until_ready();
	}

	~WebServer()
	{
		stop();
		if (thread.joinable())
		{
			thread.join();
		}
	}

	void run()
	{
		svr.listen_after_bind();
	}

	bool is_running()
	{
		return svr.is_running();
	}

	void stop()
	{
		svr.stop();
	}

	StringView getUrl() const
	{
		return url;
	}

	void allowIPAddress(uint32_t ipAddress)
	{
		std::unique_lock lock(mutex_);

		auto itr = allowedIPs_.find(ipAddress);
		if (itr == allowedIPs_.end())
		{
			allowedIPs_.insert({ ipAddress, 1 });
		}
		else
		{
			++itr->second;
		}
	}

	void removeIPAddress(uint32_t ipAddress)
	{
		std::unique_lock lock(mutex_);

		auto itr = allowedIPs_.find(ipAddress);
		if (itr == allowedIPs_.end())
		{
			return;
		}

		if (itr->second > 1)
		{
			--itr->second;
		}
		else
		{
			allowedIPs_.erase(itr);
		}
	}
};

class PlayerCustomModelsData final : public IPlayerCustomModelsData
{
private:
	IPlayer& player;
	uint32_t skin_ = 0;
	bool customVehicles_ = false;
	LazySkins::Viewer lazySkins_;
	bool hasModelList_ = false;
	TimePoint lastCombat_;
	std::pair<ModelDownloadType, uint32_t> requestedFile_;

public:
	PlayerCustomModelsData(IPlayer& player)
		: player(player)
		, requestedFile_ { ModelDownloadType::NONE, 0 }
	{
	}

	uint32_t getCustomSkin() const override
	{
		return skin_;
	}

	void setCustomSkin(const uint32_t skinModel) override
	{
		skin_ = skinModel;
	}

	LazySkins::Viewer& lazySkins() { return lazySkins_; }

	void setHasModelList() { hasModelList_ = true; }
	bool hasModelList() const { return hasModelList_; }

	void setLastCombat(TimePoint time) { lastCombat_ = time; }
	TimePoint getLastCombat() const { return lastCombat_; }

	void setRequestedFile(ModelDownloadType type, uint32_t checksum)
	{
		requestedFile_ = { type, checksum };
	}

	virtual bool sendDownloadUrl(StringView url) const override
	{
		if (requestedFile_.first == ModelDownloadType::NONE)
		{
			return false;
		}
		NetCode::RPC::ModelUrl downloadLink(url, static_cast<uint8_t>(requestedFile_.first), requestedFile_.second);
		PacketHelper::send(downloadLink, player);
		return true;
	}

	bool supportsCustomVehicles() const override
	{
		return customVehicles_;
	}

	void setSupportsCustomVehicles(bool supported) override
	{
		customVehicles_ = supported;
	}

	void reset() override
	{
		skin_ = 0;
		customVehicles_ = false;
		lazySkins_ = LazySkins::Viewer();
		lastCombat_ = TimePoint();
		requestedFile_ = { ModelDownloadType::NONE, 0 };
	}

	void freeExtension() override
	{
		delete this;
	}
};

class CustomModelsComponent final : public ICustomModelsComponent, public PlayerConnectEventHandler, public PlayerShotEventHandler, public PlayerDamageEventHandler, public CoreEventHandler
{
private:
	ICore* core = nullptr;
	IPlayerPool* players = nullptr;
	IActorsComponent* actors = nullptr;

	WebServer* webServer = nullptr;

	std::vector<ModelInfo*> storage;
	FlatHashMap<uint32_t, uint16_t> baseModels;
	FlatHashMap<int32_t, int32_t> customVehicleBases;
	FlatHashMap<uint32_t, std::pair<ModelDownloadType, ModelInfo*>> checksums;

	bool enabled = true;
	uint16_t modelsPort = 7777;
	String modelsPath = "models";
	String webServerBindAddress = "";
	String cdn = "";
	bool usingCdn = false;
	uint16_t httpThreads = 50; // default max_players is 50
	bool showCRCLogs = false;
	bool lazySkins = false;
	TimePoint nextLazyScan;

	FlatHashMap<int32_t, ModelInfo*> lazySkinModels;

	static constexpr Milliseconds LAZY_SCAN_INTERVAL = Milliseconds(250);
	static constexpr Milliseconds LAZY_COMBAT_COOLDOWN = Milliseconds(8000);

	DefaultEventDispatcher<PlayerModelsEventHandler> eventDispatcher;

	struct RequestDownloadLinkEventHandler : public SingleNetworkInEventHandler
	{
		CustomModelsComponent& self;

		RequestDownloadLinkEventHandler(CustomModelsComponent& modelsComponent)
			: self(modelsComponent)
		{
		}

		bool onReceive(IPlayer& peer, NetworkBitStream& bs) override
		{
			uint32_t checksum;

			if (!bs.readUINT32(checksum))
				return false;

			const auto& itr = self.checksums.find(checksum);

			if (itr == self.checksums.end())
				return true;

			const auto& type = itr->second.first;

			PlayerCustomModelsData* data = queryExtension<PlayerCustomModelsData>(peer);
			if (data != nullptr)
			{
				data->setRequestedFile(type, checksum);
			}
			if (self.eventDispatcher.stopAtFalse(
					[&peer, &type, &checksum](PlayerModelsEventHandler* handler)
					{
						return handler->onPlayerRequestDownload(peer, type, checksum);
					}))
			{
				const auto& model = itr->second.second;
				const auto& file = type == ModelDownloadType::DFF ? model->getDFF() : model->getTXD();
				NetCode::RPC::ModelUrl urlRPC(httplib::encode_uri(self.getWebUrl().data() + file.name), static_cast<uint8_t>(type), file.checksum);
				PacketHelper::send(urlRPC, peer);
			}
			if (data != nullptr)
			{
				data->setRequestedFile(ModelDownloadType::NONE, 0);
			}
			return true;
		}
	} requestDownloadLinkHandler;

	struct FinishDownloadHandler : public SingleNetworkInEventHandler
	{
		CustomModelsComponent& self;

		FinishDownloadHandler(CustomModelsComponent& component)
			: self(component)
		{
		}

		bool onReceive(IPlayer& peer, NetworkBitStream& bs) override
		{
			NetCode::RPC::DownloadCompleted dlcompleted;
			PlayerCustomModelsData* data = self.lazySkins ? queryExtension<PlayerCustomModelsData>(peer) : nullptr;
			if (data != nullptr)
			{
				int32_t skin = 0;
				const auto finish = data->lazySkins().onFinish(skin);
				if (finish != LazySkins::Viewer::Finish::Gamemode)
				{
					PacketHelper::send(dlcompleted, peer);
					syncWorld(peer, *data);
					if (finish == LazySkins::Viewer::Finish::SkinReady)
					{
						self.refreshWearers(peer, skin);
						self.core->logLn(LogLevel::Debug, "[artwork:lazy] Player %d has skin %d", peer.getID(), skin);
					}
					return true;
				}
			}

			self.eventDispatcher.dispatch(
				&PlayerModelsEventHandler::onPlayerFinishedDownloading,
				peer);

			PacketHelper::send(dlcompleted, peer);
			return true;
		}
	} finishDownloadHandler;

	/// Sees every world change the server sends, except the ones made here (sent without events).
	struct WorldChangeHandler : public SingleNetworkOutEventHandler
	{
		CustomModelsComponent& self;

		WorldChangeHandler(CustomModelsComponent& component)
			: self(component)
		{
		}

		bool onSend(IPlayer* peer, NetworkBitStream& bs) override
		{
			if (peer == nullptr || !self.isLazyViewer(*peer))
			{
				return true;
			}
			PlayerCustomModelsData* data = queryExtension<PlayerCustomModelsData>(*peer);
			NetCode::RPC::SetPlayerVirtualWorld setWorld;
			const bool valid = bs.readINT32(setWorld.worldId);
			bs.resetReadPointer();
			return data == nullptr || !valid || !data->lazySkins().holdWorldChange(lazyNow(), setWorld.worldId);
		}
	} worldChangeHandler;

	static LazySkins::Millis lazyNow()
	{
		return duration_cast<Milliseconds>(Time::now().time_since_epoch()).count();
	}

	bool isLazyViewer(IPlayer& player) const
	{
		return lazySkins && !player.isBot() && player.getClientVersion() == ClientVersion::ClientVersion_SAMP_03DL;
	}

	static void sendWorlds(IPlayer& player, const std::vector<int32_t>& worlds)
	{
		for (const int32_t world : worlds)
		{
			NetCode::RPC::SetPlayerVirtualWorld setWorld;
			setWorld.worldId = world;
			NetworkBitStream bs;
			setWorld.write(bs);
			player.sendRPC(NetCode::RPC::SetPlayerVirtualWorld::PacketID, Span<uint8_t>(bs.GetData(), bs.GetNumberOfBitsUsed()), NetCode::RPC::SetPlayerVirtualWorld::PacketChannel, false);
		}
	}

	static void syncWorld(IPlayer& player, PlayerCustomModelsData& data)
	{
		sendWorlds(player, data.lazySkins().syncWorld(lazyNow(), player.getVirtualWorld()));
	}

	static void announce(IPlayer& player, const ModelInfo& model, uint32_t index)
	{
		NetCode::RPC::ModelRequest modelInfo(index, index + 1);
		model.write(modelInfo);
		PacketHelper::send(modelInfo, player);
	}

	static int32_t customSkinOf(IPlayer& player)
	{
		const auto* data = queryExtension<PlayerCustomModelsData>(player);
		return data ? static_cast<int32_t>(data->getCustomSkin()) : 0;
	}

	/// The client drew the base skin while the model was missing and does not change it by itself.
	void refreshWearers(IPlayer& viewer, int32_t skin)
	{
		for (IPlayer* wearer : players->entries())
		{
			if (customSkinOf(*wearer) != skin || (wearer != &viewer && !wearer->isStreamedInForPlayer(viewer)))
			{
				continue;
			}
			NetCode::RPC::SetPlayerSkin setSkin;
			setSkin.PlayerID = wearer->getID();
			setSkin.Skin = wearer->getSkin();
			setSkin.isDL = true;
			// The client ignores a skin it believes the player already wears, so step through the base skin.
			setSkin.CustomSkin = 0;
			PacketHelper::send(setSkin, viewer);
			setSkin.CustomSkin = skin;
			PacketHelper::send(setSkin, viewer);
		}
		if (actors)
		{
			for (IActor* actor : *actors)
			{
				if (actor->getSkin() == skin && actor->isStreamedInForPlayer(viewer))
				{
					actor->streamOutForPlayer(viewer);
					actor->streamInForPlayer(viewer);
				}
			}
		}
	}

	/// A download round may open a dialog on the client, so never start one while the viewer drives or fights.
	static bool isSafeToDownload(IPlayer& player, const PlayerCustomModelsData& data, TimePoint now)
	{
		auto* vehicle = queryExtension<IPlayerVehicleData>(player);
		if (vehicle && vehicle->getVehicle())
		{
			return false;
		}
		return now - data.getLastCombat() >= LAZY_COMBAT_COOLDOWN;
	}

public:
	StringView componentName() const override
	{
		return "CustomModels";
	}

	SemanticVersion componentVersion() const override
	{
		return SemanticVersion(OMP_VERSION_MAJOR, OMP_VERSION_MINOR, OMP_VERSION_PATCH, BUILD_NUMBER);
	}

	CustomModelsComponent()
		: requestDownloadLinkHandler(*this)
		, finishDownloadHandler(*this)
		, worldChangeHandler(*this)
	{
	}

	~CustomModelsComponent()
	{
		if (!core)
		{
			return;
		}

		NetCode::RPC::RequestTXD::removeEventHandler(*core, &requestDownloadLinkHandler);
		NetCode::RPC::RequestDFF::removeEventHandler(*core, &requestDownloadLinkHandler);
		NetCode::RPC::FinishDownload::removeEventHandler(*core, &finishDownloadHandler);
		players->getPlayerConnectDispatcher().removeEventHandler(this);
		if (lazySkins)
		{
			for (INetwork* network : core->getNetworks())
			{
				network->getPerRPCOutEventDispatcher().removeEventHandler(&worldChangeHandler, NetCode::RPC::SetPlayerVirtualWorld::PacketID);
			}
			players->getPlayerShotDispatcher().removeEventHandler(this);
			players->getPlayerDamageDispatcher().removeEventHandler(this);
			core->getEventDispatcher().removeEventHandler(this);
		}

		if (webServer)
		{
			delete webServer;
		}
	}

	void provideConfiguration(ILogger& logger, IEarlyConfig& config, bool defaults) override
	{
		if (defaults)
		{
			config.setBool("artwork.enable", enabled);
			config.setString("artwork.cdn", cdn);
			config.setString("artwork.models_path", modelsPath);
			config.setInt("network.http_threads", httpThreads);
			config.setInt("artwork.port", modelsPort);
			config.setString("artwork.web_server_bind", webServerBindAddress);
			config.setBool("artwork.show_crc_logs", showCRCLogs);
			config.setBool("artwork.lazy_skins", lazySkins);
		}
		else
		{
			// Set default values if options are not set.
			// We don't want to crash.
			if (config.getType("artwork.enable") == ConfigOptionType_None)
			{
				config.setBool("artwork.enable", enabled);
			}
			if (config.getType("artwork.cdn") == ConfigOptionType_None)
			{
				config.setString("artwork.cdn", cdn);
			}
			if (config.getType("artwork.models_path") == ConfigOptionType_None)
			{
				config.setString("artwork.models_path", modelsPath);
			}
			if (config.getType("network.http_threads") == ConfigOptionType_None)
			{
				config.setInt("network.http_threads", httpThreads);
			}
			// Add the web server port to support some old TCP plugin like Incognito's audio plugin
			if (config.getType("artwork.port") == ConfigOptionType_None)
			{
				config.setInt("artwork.port", modelsPort);
			}
			// We provide a way for users to set webserver bind address, sometimes they want it
			// To be different rather than 127.0.0.1 or server's public IP. For example, in some
			// Situations you want to bind it to 0.0.0.0, like in a docker container.
			if (config.getType("artwork.web_server_bind") == ConfigOptionType_None)
			{
				config.setString("artwork.web_server_bind", webServerBindAddress);
			}
			if (config.getType("artwork.show_crc_logs") == ConfigOptionType_None)
			{
				config.setBool("artwork.show_crc_logs", showCRCLogs);
			}
			if (config.getType("artwork.lazy_skins") == ConfigOptionType_None)
			{
				config.setBool("artwork.lazy_skins", lazySkins);
			}
		}
	}

	void onLoad(ICore* core) override
	{
		this->core = core;
		players = &core->getPlayers();
		players->getPlayerConnectDispatcher().addEventHandler(this);

		enabled = *core->getConfig().getBool("artwork.enable");
		modelsPath = String(trim(core->getConfig().getString("artwork.models_path")));
		cdn = String(trim(core->getConfig().getString("artwork.cdn")));
		httpThreads = *core->getConfig().getInt("network.http_threads");
		webServerBindAddress = String(core->getConfig().getString("artwork.web_server_bind"));
		showCRCLogs = *core->getConfig().getBool("artwork.show_crc_logs");

		NetCode::RPC::RequestTXD::addEventHandler(*core, &requestDownloadLinkHandler);
		NetCode::RPC::RequestDFF::addEventHandler(*core, &requestDownloadLinkHandler);
		NetCode::RPC::FinishDownload::addEventHandler(*core, &finishDownloadHandler);

		if (!enabled)
			return;

		lazySkins = *core->getConfig().getBool("artwork.lazy_skins");
		if (lazySkins)
		{
			for (INetwork* network : core->getNetworks())
			{
				network->getPerRPCOutEventDispatcher().addEventHandler(&worldChangeHandler, NetCode::RPC::SetPlayerVirtualWorld::PacketID);
			}
			players->getPlayerShotDispatcher().addEventHandler(this);
			players->getPlayerDamageDispatcher().addEventHandler(this);
			core->getEventDispatcher().addEventHandler(this);
			core->logLn(LogLevel::Message, "[artwork:info] Custom skins download on demand (artwork.lazy_skins)");
		}

		// Attempt to create models folder.
		try
		{
			ghc::filesystem::create_directory(modelsPath);
		}
		catch (ghc::filesystem::filesystem_error exception)
		{
			enabled = false;
			core->logLn(LogLevel::Error, "[artwork:error] Unable to create models path (%.*s).", PRINT_VIEW(modelsPath));
			core->logLn(LogLevel::Error, "%s", exception.what());
			return;
		}

		loadArtConfig();

		if (!cdn.empty())
		{
			if (!std::regex_match(cdn, rUri))
			{
				core->logLn(LogLevel::Warning, "[artwork:warn] CDN URL '%.*s' seems to be invalid, the CDN feature has been disabled.", PRINT_VIEW(cdn));
				return;
			}

			if (cdn.back() != '/')
			{
				cdn.push_back('/');
			}
			core->logLn(LogLevel::Message, "[artwork:info] Using CDN '%.*s'", PRINT_VIEW(cdn));
			usingCdn = true;
		}
	}

	void onInit(IComponentList* components) override
	{
		actors = components->queryComponent<IActorsComponent>();
	}

	void onFree(IComponent* component) override
	{
		if (component == actors)
		{
			actors = nullptr;
		}
	}

	void loadArtConfig()
	{
		std::ifstream artconfig { modelsPath + "/artconfig.txt" };

		if (artconfig.is_open())
		{
			core->logLn(LogLevel::Message, "[artwork:info] Loading artconfig.txt");
			std::string line;
			std::smatch match;
			while (std::getline(artconfig, line))
			{
				if (std::regex_match(line, match, rAddCharModel))
				{
					addCustomModel(ModelType::Skin, std::atoi(match[2].str().c_str()), std::atoi(match[1].str().c_str()), match[3].str(), match[4].str());
				}
				else if (std::regex_match(line, match, rAddCustomVehicle))
				{
					addCustomModel(ModelType::Vehicle, std::atoi(match[2].str().c_str()), std::atoi(match[1].str().c_str()), match[3].str(), match[4].str());
				}
				else if (std::regex_match(line, match, rAddSimpleModel))
				{
					addCustomModel(ModelType::Object, std::atoi(match[3].str().c_str()), std::atoi(match[2].str().c_str()), match[4].str(), match[5].str(), std::atoi(match[1].str().c_str()));
				}
				else if (std::regex_match(line, match, rAddSimpleModelTimed))
				{
					addCustomModel(ModelType::Object, std::atoi(match[3].str().c_str()), std::atoi(match[2].str().c_str()), match[4].str(), match[5].str(), std::atoi(match[1].str().c_str()), std::atoi(match[6].str().c_str()), std::atoi(match[7].str().c_str()));
				}
			}
		}
	}

	void startWebServer()
	{
		if (usingCdn || webServer)
		{
			return;
		}

		StringView bindAddress;
		StringView networkBindAddress = core->getConfig().getString("network.bind");
		if (webServerBindAddress.size())
		{
			bindAddress = StringView(webServerBindAddress.c_str(), webServerBindAddress.size());
		}
		else
		{
			if (!networkBindAddress.empty())
			{
				bindAddress = networkBindAddress;
			}
		}

		webServer = new WebServer(core, modelsPath, bindAddress, *core->getConfig().getInt("artwork.port"), core->getConfig().getString("network.public_addr"), httpThreads);

		if (webServer->is_running())
		{
			core->logLn(LogLevel::Message, "Web server is running on %.*s", PRINT_VIEW(webServer->getUrl()));

			const auto maxPlayers = *core->getConfig().getInt("max_players");
			if (httpThreads < maxPlayers / 2)
			{
				core->logLn(LogLevel::Warning, "HTTP threads count value (%d) is much lower than MAX_PLAYERS (%d). Players may encounter slow download times.", httpThreads, maxPlayers);
			}
		}
		else
		{
			core->logLn(LogLevel::Error, "Failed to start web server");
		}
	}

	void free() override
	{
		delete this;
	}

	void reset() override
	{
		// Don't reset pool here - SAMP client can't handle it and will crash.
		// Why can't we have nice things? :(

		// Someone complained about this. Let's parse artconfig again.
		loadArtConfig();
	}

	StringView getWebUrl()
	{
		return cdn.empty() ? webServer->getUrl() : cdn;
	}

	bool addCustomModel(ModelType type, int32_t id, int32_t baseId, StringView dffName, StringView txdName, int32_t virtualWorld = -1, uint8_t timeOn = 0, uint8_t timeOff = 0) override
	{
		if (!enabled)
		{
			return false;
		}

		if (type == ModelType::Skin && !(id >= MIN_CUSTOM_SKIN_ID && id <= MAX_CUSTOM_SKIN_ID))
			return false;
		else if (type == ModelType::Object && !(id >= MIN_CUSTOM_OBJECT_ID && id <= MAX_CUSTOM_OBJECT_ID))
			return false;
		else if (type == ModelType::Vehicle && (!(id >= MIN_CUSTOM_VEHICLE_ID && id <= MAX_CUSTOM_VEHICLE_ID) || baseId < 400 || baseId > 611))
			return false;
		else if (baseModels.find(id) != baseModels.end())
		{
			// Sadly this error will be displayed on gmx. Dunno what do about it.
			core->logLn(LogLevel::Error, "[artwork:error] Model %d is already in use", id);
			return false;
		}

		ModelFile dff(modelsPath, dffName);
		ModelFile txd(modelsPath, txdName);

		if (!dff.size)
		{
			core->logLn(LogLevel::Error, "[artwork:error] Cannot add custom model. %.*s doesn't exist", PRINT_VIEW(dffName));
			return false;
		}

		if (!txd.size)
		{
			core->logLn(LogLevel::Error, "[artwork:error] Cannot add custom model. %.*s doesn't exist", PRINT_VIEW(txdName));
			return false;
		}

		if (showCRCLogs)
		{
			core->logLn(LogLevel::Message, "[artwork:crc] %.*s CRC = 0x%X", PRINT_VIEW(txdName), txd.checksum);
			core->logLn(LogLevel::Message, "[artwork:crc] %.*s CRC = 0x%X", PRINT_VIEW(dffName), dff.checksum);
		}

		auto model = storage.emplace_back(new ModelInfo(type, id, baseId, dff, txd, virtualWorld, timeOn, timeOff));

		if (!model)
			return false;

		if (lazySkins && type == ModelType::Skin)
		{
			lazySkinModels.emplace(id, model);
		}
		else if (lazySkins && type == ModelType::Object)
		{
			// Lazy skins give every client its own indexes. A client that has not joined yet gets the model with its list.
			for (IPlayer* player : players->entries())
			{
				auto* data = isLazyViewer(*player) ? queryExtension<PlayerCustomModelsData>(*player) : nullptr;
				if (data && data->hasModelList())
				{
					announce(*player, *model, data->lazySkins().takeIndex());
				}
			}
		}
		else if (type != ModelType::Vehicle)
		{
			size_t dlCount = 0;
			for (const auto* entry : storage)
			{
				if (entry && entry->getType() != ModelType::Vehicle)
					++dlCount;
			}
			const auto idx = dlCount > 0 ? dlCount - 1 : 0;
			NetCode::RPC::ModelRequest modelInfo(idx, dlCount);
			model->write(modelInfo);

			for (IPlayer* player : players->entries())
			{
				if (player->getClientVersion() != ClientVersion::ClientVersion_SAMP_03DL)
					continue;

				PacketHelper::send(modelInfo, *player);
			}
		}
		else
		{
			customVehicleBases.emplace(id, baseId);
			core->logLn(LogLevel::Message, "[artwork:info] Registered custom vehicle %d (base %d): %.*s / %.*s", id, baseId, PRINT_VIEW(dffName), PRINT_VIEW(txdName));
		}

		baseModels.emplace(id, baseId);
		checksums.emplace(dff.checksum, std::make_pair(ModelDownloadType::DFF, model));
		checksums.emplace(txd.checksum, std::make_pair(ModelDownloadType::TXD, model));

		// Start web server if needed.
		startWebServer();
		return true;
	}

	bool getBaseModel(uint32_t& baseModelIdOrInput, uint32_t& customModel) override
	{
		// Check if model is default one (base).
		// If so, there's no custom model to be returned.
		if (baseModelIdOrInput >= 0 && baseModelIdOrInput < MIN_CUSTOM_SKIN_ID)
			return false;

		// Check if input is valid custom model.
		// If not treat is as base model.
		auto itr = baseModels.find(baseModelIdOrInput);
		if (itr == baseModels.end())
		{
			return false;
		}

		// Input is a custom model.
		customModel = baseModelIdOrInput;
		baseModelIdOrInput = itr->second;
		return true;
	}

	StringView getModelNameFromChecksum(uint32_t checksum) const override
	{
		const auto& itr = checksums.find(checksum);

		if (itr == checksums.end())
			return StringView();

		const auto& [type, model] = itr->second;
		const auto& file = type == ModelDownloadType::DFF ? model->getDFF() : model->getTXD();
		return file.name;
	}

	void onPlayerClientInit(IPlayer& player) override
	{
		if (player.getClientVersion() != ClientVersion::ClientVersion_SAMP_03DL)
			return;

		const auto isInJoinList = [this](const ModelInfo* entry)
		{
			return entry && entry->getType() != ModelType::Vehicle && !(lazySkins && entry->getType() == ModelType::Skin);
		};
		size_t dlModelsCount = 0;
		for (const auto* entry : storage)
		{
			if (isInJoinList(entry))
				++dlModelsCount;
		}
		size_t sentIdx = 0;
		for (const auto* entry : storage)
		{
			if (!isInJoinList(entry))
				continue;
			NetCode::RPC::ModelRequest modelInfo(sentIdx++, dlModelsCount);
			entry->write(modelInfo);
			PacketHelper::send(modelInfo, player);
		}

		if (auto* data = queryExtension<PlayerCustomModelsData>(player))
		{
			data->setHasModelList();
			data->lazySkins().join(dlModelsCount, player.getVirtualWorld());
		}

		// If client reconnected (lost connection to the server) let's force it to download files if there are any.
		NetCode::RPC::SetPlayerVirtualWorld setWorld;
		setWorld.worldId = player.getVirtualWorld() + 1;
		PacketHelper::send(setWorld, player);
		setWorld.worldId--;
		PacketHelper::send(setWorld, player);
	}

	/// Starts skin downloads: every lazy skin worn by the viewer, or by a player or actor streamed in for them.
	void onTick(Microseconds elapsed, TimePoint now) override
	{
		if (now < nextLazyScan)
		{
			return;
		}
		nextLazyScan = now + LAZY_SCAN_INTERVAL;

		std::vector<std::pair<IPlayer*, int32_t>> wearers;
		for (IPlayer* player : players->entries())
		{
			const int32_t skin = customSkinOf(*player);
			if (lazySkinModels.count(skin))
			{
				wearers.emplace_back(player, skin);
			}
		}
		std::vector<std::pair<IActor*, int32_t>> actorWearers;
		if (actors)
		{
			for (IActor* actor : *actors)
			{
				if (lazySkinModels.count(actor->getSkin()))
				{
					actorWearers.emplace_back(actor, actor->getSkin());
				}
			}
		}

		const LazySkins::Millis nowMs = lazyNow();
		std::vector<int32_t> needed;
		for (IPlayer* viewer : players->entries())
		{
			auto* data = isLazyViewer(*viewer) ? queryExtension<PlayerCustomModelsData>(*viewer) : nullptr;
			if (data == nullptr)
			{
				continue;
			}

			data->lazySkins().expire(nowMs);
			syncWorld(*viewer, *data);

			if (!isSafeToDownload(*viewer, *data, now))
			{
				continue;
			}

			needed.clear();
			const int32_t own = customSkinOf(*viewer);
			if (lazySkinModels.count(own))
			{
				needed.push_back(own);
			}
			// Streaming follows the viewer's own updates, and a client downloading outside world 0 sends none: right after a
			// world change it still lists everyone in the old world.
			const auto isNear = [viewer](const auto& wearer)
			{
				const int world = wearer.getVirtualWorld(); // -1: an actor in every world
				return (world == viewer->getVirtualWorld() || world == -1) && wearer.isStreamedInForPlayer(*viewer);
			};
			for (const auto& [wearer, skin] : wearers)
			{
				if (isNear(*wearer))
				{
					needed.push_back(skin);
				}
			}
			for (const auto& [actor, skin] : actorWearers)
			{
				if (isNear(*actor))
				{
					needed.push_back(skin);
				}
			}

			const auto download = data->lazySkins().begin(nowMs, needed);
			if (download.announce)
			{
				announce(*viewer, *lazySkinModels[download.skin], download.index);
			}
			sendWorlds(*viewer, download.worlds);
		}
	}

	bool onPlayerShotMissed(IPlayer& player, const PlayerBulletData& bulletData) override
	{
		noteCombat(player);
		return true;
	}

	bool onPlayerShotPlayer(IPlayer& player, IPlayer& target, const PlayerBulletData& bulletData) override
	{
		noteCombat(player);
		noteCombat(target);
		return true;
	}

	bool onPlayerShotVehicle(IPlayer& player, IVehicle& target, const PlayerBulletData& bulletData) override
	{
		noteCombat(player);
		return true;
	}

	bool onPlayerShotObject(IPlayer& player, IObject& target, const PlayerBulletData& bulletData) override
	{
		noteCombat(player);
		return true;
	}

	bool onPlayerShotPlayerObject(IPlayer& player, IPlayerObject& target, const PlayerBulletData& bulletData) override
	{
		noteCombat(player);
		return true;
	}

	void onPlayerTakeDamage(IPlayer& player, IPlayer* from, float amount, unsigned weapon, BodyPart part) override
	{
		noteCombat(player);
	}

	void onPlayerGiveDamage(IPlayer& player, IPlayer& to, float amount, unsigned weapon, BodyPart part) override
	{
		noteCombat(player);
	}

	static void noteCombat(IPlayer& player)
	{
		if (auto* data = queryExtension<PlayerCustomModelsData>(player))
		{
			data->setLastCombat(Time::now());
		}
	}

	IEventDispatcher<PlayerModelsEventHandler>& getEventDispatcher() override
	{
		return eventDispatcher;
	}

	void onPlayerConnect(IPlayer& player) override
	{
		player.addExtension(new PlayerCustomModelsData(player), true);

		if (player.getClientVersion() != ClientVersion::ClientVersion_SAMP_03DL || !webServer)
		{
			return;
		}

		webServer->allowIPAddress(player.getNetworkData().networkID.address.v4);
	}

	void onPlayerDisconnect(IPlayer& player, PeerDisconnectReason reason) override
	{
		if (player.getClientVersion() != ClientVersion::ClientVersion_SAMP_03DL || !webServer)
		{
			return;
		}

		webServer->removeIPAddress(player.getNetworkData().networkID.address.v4);
	}

	bool isValidCustomModel(int32_t modelId) const override
	{
		return baseModels.find(modelId) != baseModels.end();
	}

	bool getCustomModelPath(int32_t modelId, StringView& dffPath, StringView& txdPath) const override
	{
		auto model = std::find_if(storage.begin(), storage.end(), [&](const auto& model)
			{
				return model->getId() == modelId;
			});

		if (model != storage.end())
		{
			dffPath = (*model)->getDFF().name;
			txdPath = (*model)->getTXD().name;
			return true;
		}
		return false;
	}

	int32_t getCustomVehicleBaseModel(int32_t modelId) const override
	{
		const auto itr = customVehicleBases.find(modelId);
		return itr != customVehicleBases.end() ? itr->second : 0;
	}

	bool isValidCustomVehicleModel(int32_t modelId) const override
	{
		return customVehicleBases.find(modelId) != customVehicleBases.end();
	}
};

COMPONENT_ENTRY_POINT()
{
	return new CustomModelsComponent();
}
