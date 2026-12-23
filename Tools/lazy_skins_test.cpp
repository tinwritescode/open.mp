/*
 *  This Source Code Form is subject to the terms of the Mozilla Public License,
 *  v. 2.0. If a copy of the MPL was not distributed with this file, You can
 *  obtain one at http://mozilla.org/MPL/2.0/.
 */

// c++ -std=c++17 -Wall -Wextra -Werror Tools/lazy_skins_test.cpp -o /tmp/lazy_skins_test && /tmp/lazy_skins_test

#include "../Server/Components/CustomModels/lazy_skins.hpp"

#include <cstdio>
#include <cstdlib>

using namespace LazySkins;
using Phase = Viewer::Phase;
using Finish = Viewer::Finish;
using Worlds = std::vector<int32_t>;

#define CHECK(condition)                                                  \
	do                                                                    \
	{                                                                     \
		if (!(condition))                                                 \
		{                                                                 \
			std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); \
			std::exit(1);                                                 \
		}                                                                 \
	} while (0)

static Finish finish(Viewer& viewer)
{
	int32_t skin;
	return viewer.onFinish(skin);
}

/// A viewer in `world` that finished a join list of 100 models.
static Viewer joined(int32_t world = 0)
{
	Viewer viewer;
	viewer.join(100, world);
	CHECK(finish(viewer) == Finish::Gamemode);
	return viewer;
}

static void downloadsOneSkinPerRound()
{
	Viewer viewer = joined();
	auto download = viewer.begin(0, { 20011, 20011, 20012 });
	CHECK(download.skin == 20011 && download.announce && download.index == 100);
	CHECK(download.worlds == Worlds({ PULSE_WORLD, 0 }));
	CHECK(viewer.begin(1, { 20011, 20012 }).skin == 0);

	int32_t skin;
	CHECK(viewer.onFinish(skin) == Finish::SkinReady && skin == 20011);
	CHECK(viewer.syncWorld(2, 0).empty());

	download = viewer.begin(2, { 20011, 20012 });
	CHECK(download.skin == 20012 && download.index == 101);
	CHECK(finish(viewer) == Finish::SkinReady);
	CHECK(viewer.begin(3, { 20011, 20012 }).skin == 0);
	CHECK(viewer.takeIndex() == 102);
}

static void waitsForTheJoin()
{
	Viewer viewer;
	CHECK(viewer.begin(0, { 20011 }).skin == 0);
	viewer.join(100, 0);
	viewer.holdWorldChange(0, 1);
	viewer.holdWorldChange(0, 0);
	viewer.expire(600000);
	CHECK(viewer.begin(600000, { 20011 }).skin == 0);
	CHECK(finish(viewer) == Finish::Gamemode);
	CHECK(viewer.begin(600000, { 20011 }).skin == 20011);

	Viewer withoutModels;
	withoutModels.join(0, 0);
	CHECK(withoutModels.begin(0, { 20011 }).index == 0 && withoutModels.phase() == Phase::Downloading);
}

static void returnsToAnotherWorld()
{
	Viewer viewer = joined(7);
	CHECK(viewer.begin(0, { 20011 }).worlds == Worlds({ 0 }));
	CHECK(viewer.syncWorld(1, 7).empty());
	CHECK(finish(viewer) == Finish::SkinReady);
	CHECK(viewer.syncWorld(2, 7) == Worlds({ 7 }));
	CHECK(viewer.phase() == Phase::Returning && viewer.begin(3, { 20012 }).skin == 0);
	CHECK(finish(viewer) == Finish::Returned);
	CHECK(viewer.syncWorld(4, 7).empty());
	CHECK(viewer.begin(4, { 20012 }).worlds == Worlds({ 0 }));

	// A client that does not answer the return is not stuck.
	CHECK(finish(viewer) == Finish::SkinReady);
	viewer.syncWorld(5, 7);
	viewer.expire(5 + RETURN_TIMEOUT);
	CHECK(viewer.phase() == Phase::Idle && viewer.syncWorld(5 + RETURN_TIMEOUT, 7).empty());
}

static void gamemodeWorldChangesWin()
{
	// Not during a skin download: sent at once, and no skin starts until the gamemode's round ends.
	Viewer viewer = joined();
	CHECK(!viewer.holdWorldChange(0, 41000));
	CHECK(viewer.begin(1, { 20011 }).skin == 0);
	CHECK(finish(viewer) == Finish::Gamemode);
	CHECK(viewer.begin(2, { 20011 }).skin == 20011);

	// During one: held until it ends, and the next answer belongs to the gamemode.
	CHECK(viewer.holdWorldChange(3, 8000));
	CHECK(viewer.syncWorld(4, 8000).empty());
	CHECK(finish(viewer) == Finish::SkinReady);
	CHECK(viewer.syncWorld(5, 8000) == Worlds({ 8000 }));
	CHECK(viewer.begin(6, { 20012 }).skin == 0);
	CHECK(finish(viewer) == Finish::Gamemode);

	// Held no longer than the limit, and the skin is not marked as failed.
	CHECK(viewer.begin(10, { 20012 }).skin == 20012);
	CHECK(viewer.holdWorldChange(11, 8001));
	viewer.expire(11 + HELD_WORLD_TIMEOUT - 1);
	CHECK(viewer.phase() == Phase::Downloading);
	viewer.expire(11 + HELD_WORLD_TIMEOUT);
	CHECK(viewer.syncWorld(2011, 8001) == Worlds({ 8001 }));
	CHECK(finish(viewer) == Finish::Gamemode);
	const auto retry = viewer.begin(2012, { 20012 });
	CHECK(retry.skin == 20012 && !retry.announce);

	// A held change to world 0 still starts a round: the client is already there, so it needs a detour.
	CHECK(viewer.holdWorldChange(2013, 0));
	CHECK(finish(viewer) == Finish::SkinReady);
	CHECK(viewer.syncWorld(2014, 0) == Worlds({ PULSE_WORLD, 0 }));
	CHECK(finish(viewer) == Finish::Gamemode);
}

static void repeatedWorldDoesNotBlock()
{
	Viewer viewer = joined(7);
	CHECK(!viewer.holdWorldChange(0, 7));
	CHECK(viewer.begin(1, { 20011 }).skin == 20011);
}

static void clientsThatIgnoreWorldsAreNotBlocked()
{
	Viewer viewer = joined();
	viewer.holdWorldChange(0, 41000);
	viewer.expire(WORLD_ROUND_TIMEOUT - 1);
	CHECK(viewer.begin(WORLD_ROUND_TIMEOUT - 1, { 20011 }).skin == 0);
	viewer.expire(WORLD_ROUND_TIMEOUT);
	CHECK(viewer.begin(WORLD_ROUND_TIMEOUT, { 20011 }).skin == 20011);
}

static void retriesThenGivesUp()
{
	Viewer viewer = joined();
	Millis now = 0;
	for (int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt)
	{
		const auto download = viewer.begin(now, { 20011 });
		CHECK(download.skin == 20011 && download.announce == (attempt == 0));
		now += DOWNLOAD_TIMEOUT;
		viewer.expire(now);
		CHECK(viewer.phase() == Phase::Idle && !viewer.isLoaded(20011));
		// Other skins do not wait for the retry.
		CHECK(viewer.begin(now, { 20011, 20012 + attempt }).skin == 20012 + attempt);
		CHECK(finish(viewer) == Finish::SkinReady);
		now += RETRY_DELAY;
	}
	CHECK(viewer.begin(now + 1000 * RETRY_DELAY, { 20011 }).skin == 0);
}

int main()
{
	downloadsOneSkinPerRound();
	waitsForTheJoin();
	returnsToAnotherWorld();
	gamemodeWorldChangesWin();
	repeatedWorldDoesNotBlock();
	clientsThatIgnoreWorldsAreNotBlocked();
	retriesThenGivesUp();
	std::puts("lazy_skins: ok");
}
