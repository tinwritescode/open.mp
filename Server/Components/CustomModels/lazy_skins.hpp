/*
 *  This Source Code Form is subject to the terms of the Mozilla Public License,
 *  v. 2.0. If a copy of the MPL was not distributed with this file, You can
 *  obtain one at http://mozilla.org/MPL/2.0/.
 */

// GTAVLC fork: decides when a 0.3.DL client downloads a custom skin (`artwork.lazy_skins`).
//
// A 0.3.DL client downloads every skin it was told about, whatever virtual world the skin has, so a lazy skin is left out
// of the list sent at join. When a viewer needs one, the server announces it (ModelRequest) and changes the client's
// world to start a download round. The client answers the round with FinishDownload. Only that client's idea of its world
// changes; IPlayer::getVirtualWorld() does not, so streaming and the gamemode are unaffected.
//
// The round runs in world 0 because the Windows client switches the local player's physics off while it downloads in any
// other world. One skin per round: its index is then the highest one, which lets the web client hide the dialog.
//
// This file has no networking and no SDK types, so Tools/lazy_skins_test.cpp can run it on any host.

#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <vector>

namespace LazySkins
{
/// A world nobody uses (the gamemode's highest are per-owner worlds below 5,000,000). The client only starts a round when
/// its world really changes, so a client already in world 0 is sent here and straight back.
constexpr int32_t PULSE_WORLD = 2000000000;

/// Milliseconds on any monotonic clock.
using Millis = int64_t;

constexpr Millis DOWNLOAD_TIMEOUT = 20000;
/// The round after returning to the real world is fully cached, so its answer takes one round trip.
constexpr Millis RETURN_TIMEOUT = 3000;
/// Longest wait of a gamemode world change that arrives in the middle of a skin download.
constexpr Millis HELD_WORLD_TIMEOUT = 2000;
/// Clients that never answer a world change must not block lazy skins forever. Long enough for a slow interior download:
/// its late answer would be taken for the skin's.
constexpr Millis WORLD_ROUND_TIMEOUT = 30000;
constexpr Millis RETRY_DELAY = 30000;
constexpr int MAX_ATTEMPTS = 3;

/// Download state of one viewer.
class Viewer
{
public:
	enum class Phase
	{
		Joining, ///< The client has not finished the models of the join list.
		Idle,
		Downloading,
		Returning, ///< The client was sent back to its real world and still has to finish that cached round.
	};

	/// What a FinishDownload from the client means.
	enum class Finish
	{
		Gamemode, ///< A round of the join or of the real world: the gamemode must hear about it.
		SkinReady, ///< The skin is on the client. Call syncWorld() next.
		Returned, ///< The cached round after a skin download. Call syncWorld() next.
	};

	struct Download
	{
		int32_t skin = 0; ///< 0: nothing to download.
		bool announce = false; ///< False for a retry: the client already has the entry.
		uint32_t index = 0; ///< Entry index for the announcement. The client needs them without gaps.
		std::vector<int32_t> worlds; ///< Worlds to send, in order.
	};

	/// The join list was sent, with this many models.
	void join(uint32_t models, int32_t world)
	{
		nextIndex_ = std::max(nextIndex_, models);
		clientWorld_ = world;
		phase_ = models == 0 ? Phase::Idle : Phase::Joining;
	}

	/// Index for a model announced outside of begin().
	uint32_t takeIndex() { return nextIndex_++; }

	/// `needed` lists the skins worn near the viewer right now, most important first; a skin nobody wears any more is
	/// simply no longer in it.
	Download begin(Millis now, const std::vector<int32_t>& needed)
	{
		Download download;
		if (phase_ != Phase::Idle || worldRoundUntil_ != 0)
		{
			return download;
		}
		for (const int32_t skin : needed)
		{
			if (loaded_.count(skin))
			{
				continue;
			}
			const auto failure = failures_.find(skin);
			if (failure != failures_.end() && (failure->second.attempts >= MAX_ATTEMPTS || now < failure->second.retryAt))
			{
				continue;
			}

			download.skin = skin;
			download.announce = announced_.insert(skin).second;
			if (download.announce)
			{
				download.index = takeIndex();
			}
			if (clientWorld_ == 0)
			{
				download.worlds.push_back(PULSE_WORLD);
			}
			download.worlds.push_back(0);

			clientWorld_ = 0;
			active_ = skin;
			phase_ = Phase::Downloading;
			deadline_ = now + DOWNLOAD_TIMEOUT;
			break;
		}
		return download;
	}

	Finish onFinish(int32_t& skin)
	{
		skin = 0;
		switch (phase_)
		{
		case Phase::Downloading:
			skin = active_;
			loaded_.insert(active_);
			failures_.erase(active_);
			stop();
			return Finish::SkinReady;
		case Phase::Returning:
			phase_ = Phase::Idle;
			return Finish::Returned;
		default:
			phase_ = Phase::Idle;
			worldRoundUntil_ = 0;
			return Finish::Gamemode;
		}
	}

	/// The gamemode changed the real world. Returns true if the change must wait for syncWorld(), because sending it now
	/// would mix its FinishDownload with ours.
	bool holdWorldChange(Millis now, int32_t world)
	{
		if (phase_ == Phase::Downloading || phase_ == Phase::Returning)
		{
			worldHeld_ = true;
			deadline_ = std::min(deadline_, now + HELD_WORLD_TIMEOUT);
			return true;
		}
		if (world != clientWorld_)
		{
			clientWorld_ = world;
			worldRoundUntil_ = now + WORLD_ROUND_TIMEOUT;
		}
		return false;
	}

	/// Worlds to send, in order, so that the client is in its real world again and the gamemode gets the FinishDownload of
	/// a change that was held.
	std::vector<int32_t> syncWorld(Millis now, int32_t world)
	{
		std::vector<int32_t> worlds;
		if (phase_ != Phase::Idle || (!worldHeld_ && world == clientWorld_))
		{
			return worlds;
		}
		if (world == clientWorld_)
		{
			worlds.push_back(PULSE_WORLD);
		}
		worlds.push_back(world);
		clientWorld_ = world;
		if (worldHeld_)
		{
			worldHeld_ = false;
			worldRoundUntil_ = now + WORLD_ROUND_TIMEOUT;
		}
		else
		{
			phase_ = Phase::Returning;
			deadline_ = now + RETURN_TIMEOUT;
		}
		return worlds;
	}

	/// Gives up on answers that did not come. Call syncWorld() next.
	void expire(Millis now)
	{
		if (worldRoundUntil_ != 0 && now >= worldRoundUntil_)
		{
			worldRoundUntil_ = 0;
		}
		if ((phase_ != Phase::Downloading && phase_ != Phase::Returning) || now < deadline_)
		{
			return;
		}
		// A download cut short by the gamemode is not the client's failure.
		if (phase_ == Phase::Downloading && !worldHeld_)
		{
			Failure& failure = failures_[active_];
			++failure.attempts;
			failure.retryAt = now + RETRY_DELAY;
		}
		stop();
	}

	Phase phase() const { return phase_; }
	bool isLoaded(int32_t skin) const { return loaded_.count(skin) != 0; }

private:
	struct Failure
	{
		int attempts = 0;
		Millis retryAt = 0;
	};

	void stop()
	{
		active_ = 0;
		phase_ = Phase::Idle;
	}

	Phase phase_ = Phase::Joining;
	int32_t active_ = 0;
	int32_t clientWorld_ = 0; ///< The world the client believes it is in.
	uint32_t nextIndex_ = 0;
	Millis deadline_ = 0;
	Millis worldRoundUntil_ = 0; ///< Non-zero while a round of the real world is open.
	bool worldHeld_ = false;
	std::set<int32_t> announced_;
	std::set<int32_t> loaded_;
	std::map<int32_t, Failure> failures_;
};
}
