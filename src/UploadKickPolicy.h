//
// This file is part of the aMule Project.
//
// Copyright (c) 2003-2026 aMule Team ( https://amule-org.github.io )
//
// Any parts of this program derived from the xMule, lMule or eMule project,
// or contributed by third-party developers are copyrighted by their
// respective authors.
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program; if not, write to the Free Software
// Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301, USA
//

#ifndef UPLOADKICKPOLICY_H
#define UPLOADKICKPOLICY_H

#include "Types.h"

#include <common/Constants.h> // Needed for UNLIMITED

#include <cstddef>
#include <limits>

/**
 * The slow-client rule of the broadband branch: when every slot is busy, the line still has room
 * and enough clients are waiting, drop the slowest upload so its slot can go to a faster client.
 *
 * Speeds are 60-second averages in KiB/s, limits are KiB/s.
 */
namespace UploadKickPolicy
{

/**
 * What the rule says about a slot. Goes out over EC and is shown as "warnings" by amuleweb and the
 * client lists, so the values are fixed.
 */
enum Status : uint32
{
	QueueTooShort = 0, //!< the slowest slot, but too few clients wait for it
	SoftKick = 1,      //!< the slowest slot; at most one kick a minute
	HardKick = 2,      //!< the slowest slot, with a long queue; at most one kick every 30 seconds
	LineFull = 3,      //!< uploads already use 85% of the limit
	SpeedsEven = 4,    //!< the slowest slot has at least 75% of the speed of the fastest
	SlotsFree = 5,
	NotSlowest = 6,
	TooManyNew = 7 //!< over a quarter of the slots are in their first minute
};

/** The speeds of all upload slots, seen from one of them. */
struct SlotSpeeds
{
	uint32 fastest = 0;
	uint32 slowest = std::numeric_limits<uint32>::max();
	uint32 total = 0;
	std::size_t slots = 0;
	std::size_t newSlots = 0;
	bool judgedIsSlowest = false;

	/** Add a slot. A @a speed of 0 marks a slot in its first minute, which has no average yet. */
	void Add(uint32 speed, bool isJudged)
	{
		++slots;
		if (speed == 0) {
			++newSlots;
			return;
		}
		if (speed > fastest) {
			fastest = speed;
		}
		if (speed < slowest) {
			slowest = speed;
			judgedIsSlowest = isJudged;
		}
		total += speed;
	}

	/** @a speed in percent of the fastest slot. */
	uint32 Quality(uint32 speed) const { return fastest ? speed * 100 / fastest : 0; }
};

/** Without an upload limit there is no "85% of the line", so that check never holds a kick back. */
inline Status Judge(const SlotSpeeds &speeds, uint32 maxUpload, uint32 maxSlots, std::size_t waiting)
{
	if (maxUpload != UNLIMITED && speeds.total * 100 / maxUpload >= 85) {
		return LineFull;
	}
	if (speeds.Quality(speeds.slowest) >= 75) {
		return SpeedsEven;
	}
	if (speeds.slots < maxSlots) {
		return SlotsFree;
	}
	if (speeds.newSlots > speeds.slots / 4) {
		return TooManyNew;
	}
	if (!speeds.judgedIsSlowest) {
		return NotSlowest;
	}
	if (waiting < maxSlots) {
		return QueueTooShort;
	}
	return waiting < std::size_t(maxSlots) * 3 ? SoftKick : HardKick;
}

/** Milliseconds that must pass since the last kick, or 0 when @a status is not a kick. */
inline uint64 KickInterval(Status status)
{
	return status == SoftKick ? 60000 : status == HardKick ? 30000 : 0;
}

} // namespace UploadKickPolicy

#endif // UPLOADKICKPOLICY_H
