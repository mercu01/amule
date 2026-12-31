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

#include <muleunit/test.h>

#include <vector>

#include "UploadKickPolicy.h"

using namespace muleunit;
using namespace UploadKickPolicy;

DECLARE_SIMPLE(UploadKickPolicy)

namespace
{
/** The slots at @a speeds (KiB/s), judging the one at index @a judged. */
SlotSpeeds Slots(const std::vector<uint32> &speeds, std::size_t judged)
{
	SlotSpeeds result;
	for (std::size_t i = 0; i < speeds.size(); ++i) {
		result.Add(speeds[i], i == judged);
	}
	return result;
}

// Five busy slots with one clearly slower than the rest, on a line with room to spare.
const std::vector<uint32> kOneSlow = { 1000, 900, 100, 950, 980 };
constexpr std::size_t kSlow = 2;
constexpr uint32 kLimit = 10000;
constexpr uint32 kSlots = 5;
} // namespace

TEST(UploadKickPolicy, KicksHarderAsTheQueueGrows)
{
	const SlotSpeeds slots = Slots(kOneSlow, kSlow);
	ASSERT_TRUE(Judge(slots, kLimit, kSlots, 4) == QueueTooShort);
	ASSERT_TRUE(Judge(slots, kLimit, kSlots, 5) == SoftKick);
	ASSERT_TRUE(Judge(slots, kLimit, kSlots, 14) == SoftKick);
	ASSERT_TRUE(Judge(slots, kLimit, kSlots, 15) == HardKick);

	ASSERT_EQUALS(uint64(0), KickInterval(QueueTooShort));
	ASSERT_EQUALS(uint64(60000), KickInterval(SoftKick));
	ASSERT_EQUALS(uint64(30000), KickInterval(HardKick));
}

TEST(UploadKickPolicy, OnlyTheSlowestSlotIsKicked)
{
	for (std::size_t i = 0; i < kOneSlow.size(); ++i) {
		const Status status = Judge(Slots(kOneSlow, i), kLimit, kSlots, 100);
		ASSERT_TRUE(status == (i == kSlow ? HardKick : NotSlowest));
	}
}

TEST(UploadKickPolicy, KeepsEveryoneWhenAKickWouldNotHelp)
{
	// 3930 KiB/s in use: 85% of 4623, less than 85% of 4624.
	ASSERT_TRUE(Judge(Slots(kOneSlow, kSlow), 4623, kSlots, 100) == LineFull);
	ASSERT_TRUE(Judge(Slots(kOneSlow, kSlow), 4624, kSlots, 100) == HardKick);

	ASSERT_TRUE(Judge(Slots({ 1000, 900, 750, 950, 980 }, 2), kLimit, kSlots, 100) == SpeedsEven);
	ASSERT_TRUE(Judge(Slots({ 1000, 900, 749, 950, 980 }, 2), kLimit, kSlots, 100) == HardKick);

	ASSERT_TRUE(Judge(Slots(kOneSlow, kSlow), kLimit, kSlots + 1, 100) == SlotsFree);
}

TEST(UploadKickPolicy, NewSlotsAreNotJudgedAndHoldKicksBack)
{
	// One of five in its first minute is within the quarter, two are not.
	ASSERT_TRUE(Judge(Slots({ 1000, 0, 100, 950, 980 }, 2), kLimit, kSlots, 100) == HardKick);
	ASSERT_TRUE(Judge(Slots({ 1000, 0, 100, 950, 980 }, 1), kLimit, kSlots, 100) == NotSlowest);
	ASSERT_TRUE(Judge(Slots({ 1000, 0, 100, 0, 980 }, 2), kLimit, kSlots, 100) == TooManyNew);
	ASSERT_TRUE(Judge(Slots({ 0, 0, 0, 0, 0 }, 2), kLimit, kSlots, 100) == TooManyNew);
}

// The limit used to be divided by unchecked, which crashed the core with "Max upload" at 0.
TEST(UploadKickPolicy, UnlimitedUploadStillDropsTheSlowest)
{
	ASSERT_TRUE(Judge(Slots(kOneSlow, kSlow), UNLIMITED, kSlots, 100) == HardKick);
}

TEST(UploadKickPolicy, QualityIsRelativeToTheFastestSlot)
{
	const SlotSpeeds slots = Slots(kOneSlow, kSlow);
	ASSERT_EQUALS(uint32(100), slots.Quality(1000));
	ASSERT_EQUALS(uint32(10), slots.Quality(100));
	ASSERT_EQUALS(uint32(0), SlotSpeeds().Quality(0));
}
