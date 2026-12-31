//
// This file is part of the aMule Project.
//
// Copyright (c) 2003-2026 aMule Team ( https://amule-org.github.io )
// Copyright (c) 2002-2011 Merkur ( devs@emule-project.net / http://www.emule-project.net )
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

#include "UploadQueue.h" // Interface declarations
#include "UploadQueueAddressPolicy.h"
#include "UploadKickPolicy.h"

#include <protocol/Protocols.h>
#include <protocol/ed2k/Client2Client/TCP.h>
#include <common/Macros.h>
#include <common/Constants.h>

#include <algorithm>

#include "Types.h" // Do_not_auto_remove (win32)

#ifdef __WINDOWS__
#include <winsock2.h> // Do_not_auto_remove (htonl/ntohs/inet_addr) -- legacy <winsock.h> pulls <windows.h> and trips winsock2.h:15 via later wx includes
#else
#include <sys/types.h>  // Do_not_auto_remove
#include <netinet/in.h> // Do_not_auto_remove
#include <arpa/inet.h>  // Do_not_auto_remove
#endif

#include "ServerConnect.h"   // Needed for CServerConnect
#include "KnownFile.h"       // Needed for CKnownFile
#include "Packet.h"          // Needed for CPacket
#include "ClientTCPSocket.h" // Needed for CClientTCPSocket
#include "SharedFileList.h"  // Needed for CSharedFileList
#include "updownclient.h"    // Needed for CUpDownClient
#include "amule.h"           // Needed for theApp
#include "Preferences.h"
#include "ClientList.h"
#include "Statistics.h" // Needed for theStats
#include "Logger.h"
#include <common/Format.h>
#include "UploadBandwidthThrottler.h"
#include "GuiEvents.h" // Needed for Notify_*
#include "ListenSocket.h"
#include "DownloadQueue.h"
#include "PartFile.h"

using UploadQueueAddressPolicy::HardMaxUploadSlotsPerScope;
using UploadQueueAddressPolicy::MaxUploadSlotsPerScope;

// TODO rewrite the whole networkcode, use overlapped sockets

CUploadQueue::CUploadQueue()
{
	m_nLastStartUpload = 0;
	m_lastSort = 0;
	m_lastDisplaySample = GetTickCount64();
	lastupslotHighID = true;
	m_allowKicking = true;
	m_lastSlowKick = GetTickCount64();
	m_allUploadingKnownFile = new CKnownFile;
}

void CUploadQueue::SortGetBestClient(CClientRef *bestClient)
{
	uint64 tick = GetTickCount64();
	m_lastSort = tick;
	CClientRefList::iterator it = m_waitinglist.begin();
	for (; it != m_waitinglist.end();) {
		CClientRefList::iterator it2 = it++;
		CUpDownClient *cur_client = it2->GetClient();

		// clear dead clients
		if (tick - cur_client->GetLastUpRequest() > MAX_PURGEQUEUETIME ||
			!theApp->sharedfiles->GetFileByID(cur_client->GetUploadFileID())) {
			cur_client->ClearWaitStartTime();
			RemoveFromWaitingQueue(it2);
			if (!cur_client->GetSocket()) {
				if (cur_client->Disconnected("AddUpNextClient - purged")) {
					cur_client->Safe_Delete();
					cur_client = NULL;
				}
			}
			continue;
		}

		if (cur_client->IsBanned() ||
			IsSuspended(cur_client->GetUploadFileID())) { // Banned client or suspended upload ?
			cur_client->ClearScore();
			continue;
		}

		uint32 cur_score = cur_client->CalculateScore();
		// Check if it's better than that of a previous one, and move it up then.
		CClientRefList::iterator it1 = it2;
		while (it1 != m_waitinglist.begin()) {
			--it1;
			if (cur_score > it1->GetClient()->GetScore()) {
				std::swap(*it2, *it1);
				--it2;
			} else {
				// no need to check further since list is already sorted
				break;
			}
		}
	}

	// Second pass: calculate queue rank, find the best high id client, and mark all better low id
	// clients as enabled for upload.
	uint16 rank = 1;
	bool bestClientFound = false;
	// The first client its scope cap holds back that could take a spare slot now.
	CClientRefList::iterator overCap = m_waitinglist.end();
	for (it = m_waitinglist.begin(); it != m_waitinglist.end();) {
		CClientRefList::iterator it2 = it++;
		CUpDownClient *cur_client = it2->GetClient();
		cur_client->SetUploadQueueWaitingPosition(rank++);
		if (bestClientFound) {
			// There's a better high id client
			cur_client->m_bAddNextConnect = false;
		} else {
			const bool waitsForConnect = cur_client->HasLowID() && !cur_client->IsConnected() &&
						     !cur_client->IsCallableIPv6Contact();
			const unsigned held = UploadSlotsInScope(cur_client);
			if (held >= MaxUploadSlotsPerScope) {
				cur_client->m_bAddNextConnect = false;
				if (!waitsForConnect && overCap == m_waitinglist.end() &&
					held < HardMaxUploadSlotsPerScope) {
					overCap = it2;
				}
			} else if (waitsForConnect) {
				// No better high id client, so start upload to this one once it connects
				cur_client->m_bAddNextConnect = true;
			} else {
				// We found a high id client (or a currently connected low id client, or a
				// client dialled at a native or advertised IPv6 that has not gone unanswered)
				bestClientFound = true;
				cur_client->m_bAddNextConnect = false;
				if (bestClient) {
					if (overCap != m_waitinglist.end()) {
						AddDebugLogLineN(logLocalClient,
							"Skipped upload slot for " +
								overCap->GetClient()->GetFullIP() +
								": its accounting scope holds the maximum "
								"number of slots");
					}
					bestClient->Link(cur_client CLIENT_DEBUGSTRING(
						"CUploadQueue::SortGetBestClient"));
					RemoveFromWaitingQueue(it2);
					rank--;
					lastupslotHighID = true; // VQB LowID alternate
				}
			}
		}
	}

	// A soft cap. A slot is free whenever bestClient is asked for, so with nobody else able to
	// take it, a capped client gets spare capacity only, up to the hard cap. A LowID client still
	// waiting to connect gets none above the soft cap. Once others wait, slots fill, kicking
	// resumes, and rotation brings the scope back under its cap.
	if (bestClient && !bestClientFound && overCap != m_waitinglist.end()) {
		for (it = std::next(overCap); it != m_waitinglist.end(); ++it) {
			it->GetClient()->SetUploadQueueWaitingPosition(
				it->GetClient()->GetUploadQueueWaitingPosition() - 1);
		}
		AddDebugLogLineN(logLocalClient,
			"Spare upload slot over the scope cap for " + overCap->GetClient()->GetFullIP());
		bestClient->Link(overCap->GetClient() CLIENT_DEBUGSTRING("CUploadQueue::SortGetBestClient"));
		RemoveFromWaitingQueue(overCap);
		rank--;
		lastupslotHighID = true;
	}

#ifdef __DEBUG__
	AddDebugLogLineN(logLocalClient, CFormat("Current UL queue (%d):") % (rank - 1));
	for (it = m_waitinglist.begin(); it != m_waitinglist.end(); ++it) {
		CUpDownClient *c = it->GetClient();
		AddDebugLogLineN(logLocalClient,
			CFormat("%4d %7d  %s %5d  %s") % c->GetUploadQueueWaitingPosition() % c->GetScore() %
				(c->HasLowID() ? (c->IsConnected() ? "LoCon" : "LowId") : "High ") %
				c->ECID() % c->GetUserName());
	}
#endif // __DEBUG__
}

unsigned CUploadQueue::UploadSlotsInScope(const CUpDownClient *client) const
{
	// A friend slot is the user's own grant, so no scope cap applies.
	if (client->GetFriendSlot()) {
		return 0;
	}
	return UploadQueueAddressPolicy::UploadSlotsInScope(client->GetUserAddress(),
		m_uploadinglist,
		[](const CClientRef &ref) -> const CNetworkAddress & {
			return ref.GetClient()->GetUserAddress();
		});
}

void CUploadQueue::AddUpNextClient(CUpDownClient *directadd)
{
	CUpDownClient *newclient = NULL;
	CClientRef newClientRef;
	// select next client or use given client
	if (!directadd) {
		SortGetBestClient(&newClientRef);
		newclient = newClientRef.GetClient();
#if EXTENDED_UPLOADQUEUE
		if (!newclient) {
			// Nothing to upload. Try to find something from the sources.
			if (PopulatePossiblyWaitingList() > 0) {
				newClientRef = *m_possiblyWaitingList.begin();
				m_possiblyWaitingList.pop_front();
				newclient = newClientRef.GetClient();
				AddDebugLogLineN(logLocalClient,
					"Added client from possiblyWaitingList " + newclient->GetFullIP());
			}
		}
#endif
		if (!newclient) {
			return;
		}
	} else {
		// Check if requested file is suspended or not shared (maybe deleted recently)

		if (IsSuspended(directadd->GetUploadFileID()) ||
			!theApp->sharedfiles->GetFileByID(directadd->GetUploadFileID())) {
			return;
		} else {
			newclient = directadd;
		}
	}

	if (IsDownloading(newclient)) {
		return;
	}
	// tell the client that we are now ready to upload
	if (!newclient->IsConnected()) {
		newclient->SetUploadState(US_CONNECTING);
		if (!newclient->TryToConnect(true)) {
			return;
		}
	} else {
		CPacket *packet = new CPacket(OP_ACCEPTUPLOADREQ, 0, OP_EDONKEYPROT);
		theStats::AddUpOverheadFileRequest(packet->GetPacketSize());
		AddDebugLogLineN(
			logLocalClient, "Local Client: OP_ACCEPTUPLOADREQ to " + newclient->GetFullIP());
		newclient->SendPacket(packet, true);
		newclient->SetUploadState(US_UPLOADING);
	}
	newclient->SetUpStartTime();
	newclient->ResetSessionUp();

	{
		// Guard against concurrent iteration by the disk I/O thread.
		wxMutexLocker lock(m_uploadingListMutex);
		theApp->uploadBandwidthThrottler->AddToStandardList(
			m_uploadinglist.size(), newclient->GetSocket());
		m_uploadinglist.push_back(CCLIENTREF(newclient, "CUploadQueue::AddUpNextClient"));
	}
	m_allUploadingKnownFile->AddUploadingClient(newclient);
	theStats::AddUploadingClient();

	CKnownFile *reqfile = const_cast<CKnownFile *>(newclient->GetUploadFile());
	if (reqfile) {
		reqfile->statistic.AddAccepted();
	}

	Notify_SharedCtrlRefreshClient(newclient->ECID(), AVAILABLE_SOURCE);
}

void CUploadQueue::Process()
{
	// Check if someone's waiting, if there is a slot for him,
	// or if we should try to free a slot for him
	uint64 tick = GetTickCount64();
	// Nobody waiting, or an upload started recently. (This should really check for "no HighID
	// clients queued", but the cost outweighs the benefit: as it is, a slot is freed even when
	// the whole queue is LowID and cannot take it -- just one, and the kicked client gets it
	// straight back if it has HighID.) Running out of sockets stops new clients being added,
	// but does not kick existing ones, or uploading would cease at once.
#if EXTENDED_UPLOADQUEUE
	if (tick - m_nLastStartUpload < 1000
#else
	if (m_waitinglist.empty() || tick - m_nLastStartUpload < 1000
#endif
		|| theApp->listensocket->TooManySockets()) {
		m_allowKicking = false;
		// Already a slot free, try to fill it
	} else if (m_uploadinglist.size() < GetMaxSlots()) {
		m_allowKicking = false;
		m_nLastStartUpload = tick;
		AddUpNextClient();
		// All slots taken, try to free one
	} else {
		m_allowKicking = true;
	}

	// The loop that feeds the upload slots with data.
	CClientRefList::iterator it = m_uploadinglist.begin();
	while (it != m_uploadinglist.end()) {
		// Get the client. Note! Also updates pos as a side effect.
		CUpDownClient *cur_client = it++->GetClient();

		// It seems chatting or friend slots can get stuck at times in upload.. This needs looked
		// into..
		if (!cur_client->GetSocket()) {
			RemoveFromUploadQueue(cur_client);
			if (cur_client->Disconnected(_T("CUploadQueue::Process"))) {
				cur_client->Safe_Delete();
			}
		} else if (cur_client->m_bIOError) {
			// Disk I/O thread signaled an error for this client
			RemoveFromUploadQueue(cur_client);
		} else {
			cur_client->SendBlockData();
		}
	}

	if (tick - m_lastDisplayUpdate >= 1000) {
		m_lastDisplayUpdate = tick;
		// Many peers can upload the same file. Refresh each file once, after all peer
		// snapshots are published, rather than repainting it once per peer mid-sweep.
		std::set<const CKnownFile *> files;
		for (const CClientRef &client : m_uploadinglist) {
			if (const CKnownFile *file = client.GetUploadFile()) {
				files.insert(file);
			}
		}
		for (const CKnownFile *file : files) {
			Notify_SharedFilesUpdateItem(const_cast<CKnownFile *>(file));
		}
	}

	// Save used bandwidth for speed calculations
	uint64 sentBytes = theApp->uploadBandwidthThrottler->GetNumberOfSentBytesSinceLastCallAndReset();
	(void)theApp->uploadBandwidthThrottler->GetNumberOfSentBytesOverheadSinceLastCallAndReset();

	if (sentBytes) {
		theStats::AddSentBytes(sentBytes, m_lastDisplaySample, tick);
	}

	m_lastDisplaySample = tick;

	// Periodically resort queue if it doesn't happen anyway
	if ((sint64)(tick - m_lastSort) > MIN2MS(2)) {
		SortGetBestClient();
	}
}

// Broadband branch: "slot allocation" is the number of upload slots, not the speed of one.
uint32 CUploadQueue::GetMaxSlots() const
{
	const uint32 nMaxSlots = thePrefs::useAlternativeRanges() ? thePrefs::GetSlotAllocationAltRate()
								  : thePrefs::GetSlotAllocation();
	return std::max<uint32>(nMaxSlots, 5);
}

uint32 CUploadQueue::GetMaxUpload() const
{
	return thePrefs::useAlternativeRanges() ? thePrefs::GetMaxUploadAltRate() : thePrefs::GetMaxUpload();
}

CUploadQueue::~CUploadQueue()
{
	wxASSERT(m_waitinglist.empty());
	wxASSERT(m_uploadinglist.empty());
	delete m_allUploadingKnownFile;
}

bool CUploadQueue::IsOnUploadQueue(const CUpDownClient *client) const
{
	for (CClientRefList::const_iterator it = m_waitinglist.begin(); it != m_waitinglist.end(); ++it) {
		if (it->GetClient() == client) {
			return true;
		}
	}
	return false;
}

bool CUploadQueue::IsDownloading(const CUpDownClient *client) const
{
	for (CClientRefList::const_iterator it = m_uploadinglist.begin(); it != m_uploadinglist.end(); ++it) {
		if (it->GetClient() == client) {
			return true;
		}
	}
	return false;
}

CUpDownClient *CUploadQueue::FindUploadingClient(uint32 ecid) const
{
	for (const CClientRef &ref : m_uploadinglist) {
		CUpDownClient *client = ref.GetClient();
		if (client != nullptr && client->ECID() == ecid) {
			return client;
		}
	}
	return nullptr;
}

CUpDownClient *CUploadQueue::GetWaitingClientByIP_UDP(
	const CNetworkAddress &address, uint16 nUDPPort, bool bIgnorePortOnUniqueIP, bool *pbMultipleIPs)
{
	CUpDownClient *pMatchingIPClient = NULL;

	int cMatches = 0;

	// Hoisted: the requester is one value for the whole walk, and the list runs to
	// thePrefs::GetQueueSize() entries. The out-parameter is answered on the way out,
	// as the walk below does, rather than left to whatever the caller initialised.
	if (!UploadQueueAddressPolicy::IsMatchable(address)) {
		if (pbMultipleIPs) {
			*pbMultipleIPs = false;
		}
		return nullptr;
	}
	const PeerAddressing::UdpEndpoint source{ address, nUDPPort };

	CClientRefList::iterator it = m_waitinglist.begin();
	for (; it != m_waitinglist.end(); ++it) {
		CUpDownClient *cur_client = it->GetClient();
		const bool sameAddress =
			UploadQueueAddressPolicy::Matches(address, cur_client->GetUserAddress());

		// Through MatchesUdpSource() rather than == on the two ports: a queued client
		// that never advertised a UDP port carries zero, and a relayed request naming
		// port zero would otherwise be an exact match against it. That client is then
		// charged an ask count, and on the UDP twin can be banned for it.
		if (sameAddress &&
			PeerAddressing::MatchesUdpSource(
				{ cur_client->GetUserAddress(), cur_client->GetUDPPort() }, source)) {
			return cur_client;
		} else if (sameAddress && bIgnorePortOnUniqueIP) {
			pMatchingIPClient = cur_client;
			cMatches++;
		}
	}

	if (pbMultipleIPs) {
		*pbMultipleIPs = cMatches > 1;
	}

	if (pMatchingIPClient && cMatches == 1) {
		return pMatchingIPClient;
	} else {
		return NULL;
	}
}

void CUploadQueue::AddClientToQueue(CUpDownClient *client)
{
	if (theApp->serverconnect->IsConnected() && theApp->serverconnect->IsLowID() &&
		!theApp->serverconnect->IsLocalServer(client->GetServerIP(), client->GetServerPort()) &&
		client->GetDownloadState() == DS_NONE && !client->IsFriend() &&
		theStats::GetWaitingUserCount() > 50) {
		// Well, all that issues finish in the same: don't allow to add to the queue
		return;
	}

	if (client->IsBanned()) {
		return;
	}

	client->AddAskedCount();
	client->SetLastUpRequest();

	CClientList::SourceList found = theApp->clientlist->GetClientsByHash(client->GetUserHash());

	CClientList::SourceList::iterator it = found.begin();
	while (it != found.end()) {
		CUpDownClient *cur_client = it++->GetClient();

		if (IsOnUploadQueue(cur_client)) {
			if (cur_client == client) {
				// Where LowID clients get their upload slot. They cannot be
				// contacted on reaching the top of the queue, so they are only
				// marked for uploading and get their slot through the connection
				// they initiate next. No slot is free then, so they are assigned an
				// extra one, taking the count one over the configured number; no
				// further LowID client gets a slot until a HighID client has, or a
				// slot really is free.
				if (client->m_bAddNextConnect) {
					uint32 maxSlots = GetMaxSlots();
					if (lastupslotHighID) {
						maxSlots++;
					}
					if (m_uploadinglist.size() < maxSlots &&
						UploadSlotsInScope(client) < MaxUploadSlotsPerScope) {
						client->m_bAddNextConnect = false;
						RemoveFromWaitingQueue(client);
						AddUpNextClient(client);
						lastupslotHighID = false; // LowID alternate
						return;
					}
				}

				client->SendRankingInfo();
				Notify_SharedCtrlRefreshClient(client->ECID(), AVAILABLE_SOURCE);
				return;
			} else {
				// Hash-clash, remove unidentified clients (possibly both)

				if (!cur_client->IsIdentified()) {
					// Cur_client isn't identifed, remove it
					theApp->clientlist->AddTrackClient(cur_client);

					RemoveFromWaitingQueue(cur_client);
					if (!cur_client->GetSocket()) {
						if (cur_client->Disconnected(
							    "AddClientToQueue - same userhash")) {
							cur_client->Safe_Delete();
						}
					}
				}

				if (!client->IsIdentified()) {
					// New client isn't identified, remove it
					theApp->clientlist->AddTrackClient(client);

					if (!client->GetSocket()) {
						if (client->Disconnected(
							    "AddClientToQueue - same userhash")) {
							client->Safe_Delete();
						}
					}

					return;
				}
			}
		}
	}

	// Count clients in the same address-accounting scope. Identity remains keyed by the exact
	// canonical address, while IPv6 rate limiting aggregates a delegated /64. A client without
	// an address has no host identity and is intentionally outside this cap.
	const CNetworkAddress clientAddress = client->GetUserAddress();
	// The scope is one value for the whole walk, and the list runs to
	// thePrefs::GetQueueSize() entries. Held past the loop for the refusal below.
	const CNetworkAddress clientScope = PeerAddressing::RateLimitScope(clientAddress);
	int ipCount = 0;
	if (UploadQueueAddressPolicy::IsMatchable(clientAddress)) {
		ipCount = 1;
		for (const auto &entry : m_waitinglist) {
			CUpDownClient *cur_client = entry.GetClient();
			const CNetworkAddress &otherAddress = cur_client->GetUserAddress();
			if (cur_client != client && UploadQueueAddressPolicy::IsMatchable(otherAddress) &&
				PeerAddressing::RateLimitScope(otherAddress) == clientScope) {
				ipCount++;
			}
		}
	}

	// No more than 3 clients from the same address-accounting scope may be on the upload queue.
	// Only clients actually queued are counted: an earlier check also counted the tracked
	// "deleted clients" list, so a client behind a shared or NAT IP that simply cancelled a few
	// downloads was locked out for up to two hours, cleared only by a restart. Flood protection is
	// the aggressiveness/ban path's job.
	if (ipCount > 3) {
		AddDebugLogLineN(logLocalClient,
			CFormat("Rejected upload request from %s: too many clients (%d) in the same "
				"accounting scope (%s) already on the upload queue") %
				clientAddress.ToWxString() % ipCount % clientScope.ToWxString());
		return;
	}

	CKnownFile *reqfile = const_cast<CKnownFile *>(client->GetUploadFile());
	if (reqfile) {
		reqfile->statistic.AddRequest();
	}

	if (client->IsDownloading()) {
		// he's already downloading and wants probably only another file
		CPacket *packet = new CPacket(OP_ACCEPTUPLOADREQ, 0, OP_EDONKEYPROT);
		theStats::AddUpOverheadFileRequest(packet->GetPacketSize());
		AddDebugLogLineN(
			logLocalClient, "Local Client: OP_ACCEPTUPLOADREQ to " + client->GetFullIP());
		client->SendPacket(packet, true);
		return;
	}

	// TODO find better ways to cap the list
	if (m_waitinglist.size() >= (thePrefs::GetQueueSize())) {
		return;
	}

	uint64 tick = GetTickCount64();
	client->ClearWaitStartTime();
	// if possible start upload right away; with nobody waiting the slot is spare capacity
	if (m_waitinglist.empty() && tick - m_nLastStartUpload >= 1000 &&
		m_uploadinglist.size() < GetMaxSlots() && !theApp->listensocket->TooManySockets() &&
		UploadSlotsInScope(client) < HardMaxUploadSlotsPerScope) {
		AddUpNextClient(client);
		m_nLastStartUpload = tick;
	} else {
		m_waitinglist.push_back(
			CCLIENTREF(client, "CUploadQueue::AddClientToQueue m_waitinglist.push_back"));
		SortGetBestClient();
		theStats::AddWaitingClient();
		client->ClearAskedCount();
		client->SetUploadState(US_ONUPLOADQUEUE);
		client->SendRankingInfo();
	}
}

bool CUploadQueue::RemoveFromUploadQueue(CUpDownClient *client)
{
	theApp->clientlist->AddTrackClient(client);

	// Guard the find+erase against concurrent iteration by the disk I/O thread.
	bool found = false;
	{
		wxMutexLocker lock(m_uploadingListMutex);
		CClientRefList::iterator it =
			std::find(m_uploadinglist.begin(), m_uploadinglist.end(), CCLIENTREF(client, ""));
		if (it != m_uploadinglist.end()) {
			m_uploadinglist.erase(it);
			found = true;
		}
	}

	if (found) {
		m_allUploadingKnownFile->RemoveUploadingClient(client);
		theStats::RemoveUploadingClient();
		if (client->GetTransferredUp()) {
			theStats::AddSuccessfulUpload();
			theStats::AddUploadTime(client->GetUpStartTimeDelay() / 1000);
		} else {
			theStats::AddFailedUpload();
		}
		client->SetUploadState(US_NONE);
		client->ClearUploadBlockRequests();
		return true;
	}

	return false;
}

void CUploadQueue::RequeueUnreachable(CUpDownClient *client)
{
	RemoveFromUploadQueue(client);
	if (!IsOnUploadQueue(client)) {
		m_waitinglist.emplace_back(client CLIENT_DEBUGSTRING("CUploadQueue::RequeueUnreachable"));
		theStats::AddWaitingClient();
		client->SetUploadState(US_ONUPLOADQUEUE);
	}
	client->m_bAddNextConnect = true;
	SortGetBestClient();
}

bool CUploadQueue::IsNeverKicked(const CUpDownClient *client)
{
	// Friend slots, and every client of a file with release priority.
	const CKnownFile *file = client->GetUploadFile();
	return client->GetFriendSlot() || (file && file->GetUpPriority() == PR_POWERSHARE);
}

// The slow-client rule, see UploadKickPolicy.h. Also updates the speed quality and the status shown
// for the client.
bool CUploadQueue::CheckForTimeOverLowClients(CUpDownClient *client)
{
	if (IsNeverKicked(client)) {
		return false;
	}

	UploadKickPolicy::SlotSpeeds speeds;
	for (const CClientRef &ref : m_uploadinglist) {
		speeds.Add(ref.GetClient()->GetUploadDatarateStable() / 1024, ref.GetClient() == client);
	}

	const uint32 speed = client->GetUploadDatarateStable() / 1024;
	if (speed > 0) {
		client->SetUploadDatarateQuality(speeds.Quality(speed));
	}

	const UploadKickPolicy::Status status =
		UploadKickPolicy::Judge(speeds, GetMaxUpload(), GetMaxSlots(), m_waitinglist.size());
	client->SetUploadDatarateWarnings(status);

	const uint64 interval = UploadKickPolicy::KickInterval(status);
	const uint64 tick = GetTickCount64();
	if (interval == 0 || tick - m_lastSlowKick <= interval) {
		return false;
	}
	m_lastSlowKick = tick;

	AddLogLineC(CFormat("Upload KICK client: '%s' ip: '%s' rate: '%s kb/s' rate stable: '%s kb/s' "
			    "levelKickSeconds: '%s'") %
		    client->GetUserName() % client->GetFullIP() % (client->GetUploadDatarate() / 1024.0) %
		    (client->GetUploadDatarateStable() / 1024.0) % (interval / 1000));
	return true;
}

// The session limits: 10 GB (10 MB upstream) or 3 hours (1 hour upstream). They hold even when
// nobody is waiting, so m_allowKicking is not consulted; the client goes back to the queue.
bool CUploadQueue::CheckForTimeOver(CUpDownClient *client)
{
	if (IsNeverKicked(client)) {
		return false;
	}

	if (client->GetSessionUp() > 10242880000ull) {
		const CKnownFile *file = client->GetUploadFile();
		AddLogLineC(CFormat("Upload KICK REASON: MAX UPLOAD PER SESSION 10GB - '%s' rate: '%s kb/s' "
				    "ip: '%s' file name: '%s' file size: '%s'") %
			    client->GetUserName() % (client->GetUploadDatarate() / 1024.0) %
			    client->GetFullIP() % (file ? file->GetFileName().GetPrintable() : wxString()) %
			    (file ? file->GetFileSize() : 0));
		return true;
	}

	if (client->GetUpStartTimeDelay() > 10800000) {
		AddLogLineC(CFormat("Upload KICK REASON: MAX TIME PER SESSION 3h - '%s' rate: '%s kb/s' ip: "
				    "'%s'") %
			    client->GetUserName() % (client->GetUploadDatarate() / 1024.0) %
			    client->GetFullIP());
		return true;
	}

	return false;
}

/**
 * Removes the file named by filehash from suspended_uploads_list.
 */
void CUploadQueue::ResumeUpload(const CMD4Hash &filehash)
{
	suspendedUploadsSet.erase(filehash);
	AddLogLineN(CFormat(_("Resuming uploads of file: %s")) % filehash.Encode());
}

/**
 * Stops the upload of the file named by filehash.
 *
 * terminate == false: the file is suspended while a download completes, and resumed afterwards, so
 * keeping the client makes sense. Such files go in suspendedUploadsSet.
 *
 * terminate == true: the file is deleted, so the client is not added to the waiting list. Waiting
 * clients are swept out on the next AddUpNextClient run, their file no longer being shared.
 */
uint16 CUploadQueue::SuspendUpload(const CMD4Hash &filehash, bool terminate)
{
	AddLogLineN(CFormat(_("Suspending upload of file: %s")) % filehash.Encode());
	uint16 removed = 0;

	if (!terminate) {
		suspendedUploadsSet.insert(filehash);
	}

	CClientRefList::iterator it = m_uploadinglist.begin();
	while (it != m_uploadinglist.end()) {
		CUpDownClient *potential = it++->GetClient();
		// check if the client is uploading the file we need to suspend
		if (potential->GetUploadFileID() == filehash) {
			RemoveFromUploadQueue(potential);
			// if suspend isn't permanent add it to the waiting queue
			if (terminate) {
				potential->SetUploadState(US_NONE);
			} else {
				m_waitinglist.push_back(CCLIENTREF(potential, "CUploadQueue::SuspendUpload"));
				theStats::AddWaitingClient();
				potential->SetUploadState(US_ONUPLOADQUEUE);
				potential->SendRankingInfo();
				Notify_SharedCtrlRefreshClient(potential->ECID(), AVAILABLE_SOURCE);
			}
			removed++;
		}
	}
	return removed;
}

bool CUploadQueue::RemoveFromWaitingQueue(CUpDownClient *client)
{
	CClientRefList::iterator it = m_waitinglist.begin();

	uint16 rank = 1;
	while (it != m_waitinglist.end()) {
		CClientRefList::iterator it1 = it++;
		if (it1->GetClient() == client) {
			RemoveFromWaitingQueue(it1);
			// update ranks of remaining queue
			while (it != m_waitinglist.end()) {
				it->GetClient()->SetUploadQueueWaitingPosition(rank++);
				++it;
			}
			return true;
		}
		rank++;
	}
	return false;
}

void CUploadQueue::RemoveFromWaitingQueue(CClientRefList::iterator pos)
{
	CUpDownClient *todelete = pos->GetClient();
	m_waitinglist.erase(pos);
	theStats::RemoveWaitingClient();
	if (todelete->IsBanned()) {
		todelete->UnBan();
	}
	todelete->SetUploadState(US_NONE);
	todelete->ClearScore();
	todelete->SetUploadQueueWaitingPosition(0);
}

#if EXTENDED_UPLOADQUEUE

int CUploadQueue::PopulatePossiblyWaitingList()
{
	static uint64 lastPopulate = 0;
	uint64 tick = GetTickCount64();
	int ret = m_possiblyWaitingList.size();
	if (tick - lastPopulate > MIN2MS(15)) {
		// repopulate in any case after this time
		m_possiblyWaitingList.clear();
	} else if (ret || tick - lastPopulate < SEC2MS(30)) {
		// don't retry too fast if list is empty
		return ret;
	}
	lastPopulate = tick;

	int nrDownloads = theApp->downloadqueue->GetFileCount();
	for (int idownload = 0; idownload < nrDownloads; idownload++) {
		CPartFile *download = theApp->downloadqueue->GetFileByIndex(idownload);
		if (!download || download->GetAvailablePartCount() == 0) {
			continue;
		}
		const CKnownFile::SourceSet &sources = download->GetSourceList();
		if (sources.empty()) {
			continue;
		}
		// Make a table which parts are available. No need to notify a client
		// which needs nothing we have.
		uint16 parts = download->GetPartCount();
		std::vector<bool> partsAvailable;
		partsAvailable.resize(parts);
		for (uint32 i = parts; i--;) {
			partsAvailable[i] = download->IsComplete(i);
		}
		for (CKnownFile::SourceSet::const_iterator it = sources.begin(); it != sources.end(); it++) {
			CUpDownClient *client = it->GetClient();
			if (!client || client->GetUploadFile() != download || client->HasLowID()) {
				continue;
			}
			const BitVector &partStatus = client->GetPartStatus();
			if (partStatus.size() != parts) {
				continue;
			}
			// Do we have something for him?
			bool haveSomething = false;
			for (uint32 i = parts; i--;) {
				if (partsAvailable[i] && !partStatus.get(i)) {
					haveSomething = true;
					break;
				}
			}
			if (haveSomething) {
				m_possiblyWaitingList.push_back(*it);
			}
		}
	}
	ret = m_possiblyWaitingList.size();
	AddDebugLogLineN(logLocalClient, CFormat("Populated PossiblyWaitingList: %d") % ret);
	return ret;
}

#endif // EXTENDED_UPLOADQUEUE

// File_checked_for_headers
