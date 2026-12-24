#include "ns3/abort.h"
#include "ns3/ipv4.h"
#include "ns3/log.h"
#include "ns3/packet.h"
#include "ns3/ipv4-header.h"
#include "ns3/pause-header.h"
#include "ns3/flow-id-tag.h"
#include "ns3/boolean.h"
#include "ns3/uinteger.h"
#include "ns3/double.h"
#include "switch-node.h"
#include "qbb-net-device.h"
#include "ppp-header.h"
#include "ns3/int-header.h"
#include "ns3/sr-header.h"
#include "ns3/telemetry-header.h"
#include "ns3/simulator.h"
#include "ns3/node-list.h"
#include "ns3/broadcom-egress-queue.h"
#include <algorithm>
#include <cmath>

#define DEBUG 1

namespace ns3 {
NS_LOG_COMPONENT_DEFINE("SwitchNode");
NS_OBJECT_ENSURE_REGISTERED(SwitchNode);

TypeId SwitchNode::GetTypeId (void)
{
  static TypeId tid = TypeId ("ns3::SwitchNode")
    .SetParent<Node> ()
    .AddConstructor<SwitchNode> ()
	.AddAttribute("EcnEnabled",
			"Enable ECN marking.",
			BooleanValue(false),
			MakeBooleanAccessor(&SwitchNode::m_ecnEnabled),
			MakeBooleanChecker())
    .AddAttribute("PfcEnabled",
            "Enable PFC.",
            BooleanValue(true),
            MakeBooleanAccessor(&SwitchNode::m_pfcEnabled),
            MakeBooleanChecker())
	.AddAttribute("CcMode",
			"CC mode.",
			UintegerValue(0),
			MakeUintegerAccessor(&SwitchNode::m_ccMode),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("AckHighPrio",
			"Set high priority for ACK/NACK or not",
			UintegerValue(0),
			MakeUintegerAccessor(&SwitchNode::m_ackHighPrio),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("MaxRtt",
			"Max Rtt of the network",
			UintegerValue(9000),
			MakeUintegerAccessor(&SwitchNode::m_maxRtt),
			MakeUintegerChecker<uint32_t>())
    .AddAttribute("ForwardDelay",
            "forwarding delay of the switch (us)",
            DoubleValue(0.0),
            MakeDoubleAccessor(&SwitchNode::m_forwardDelay),
            MakeDoubleChecker<double>())
    .AddAttribute("PacketSpraying",
            "Set to true to randomly route packets of a flow among ECMP",
            BooleanValue(false),
            MakeBooleanAccessor(&SwitchNode::m_packetSpraying),
            MakeBooleanChecker())
    .AddAttribute("TelemetryCounterCount",
            "Number of per-flow telemetry counters this switch allocates (N_s). "
            "Non-zero enables counting: the switch increments "
            "counter[tel.idx[srh.ptr]] for every source-routed packet it sees",
            UintegerValue(0),
            MakeUintegerAccessor(&SwitchNode::SetTelemetryCounterCount),
            MakeUintegerChecker<uint32_t>())
    .AddAttribute("SourceRouting",
            "Set to true to forward purely by the packet's Source Routing Header, bypassing ECMP/spraying",
            BooleanValue(false),
            MakeBooleanAccessor(&SwitchNode::m_sourceRouting),
            MakeBooleanChecker())
    .AddAttribute("OppStateful",
            "OmniPath Ping: keep an OP cache on this switch (false = stateless top tier)",
            BooleanValue(true),
            MakeBooleanAccessor(&SwitchNode::m_oppStateful),
            MakeBooleanChecker())
  ;
  return tid;
}

SwitchNode::SwitchNode(){
	m_oppStateful = true;
	m_ssHasCur = m_ssCurDone = m_ssBusy = m_ssResetArmed = false;
	m_ssTarget = MeasLink::NONE;
	m_telemetryCounting = false;
	m_telemetryNoIndex = 0;
	m_telemetryOutOfRange = 0;
	m_telemetryNoHeader = 0;
	m_srPtrOutOfRange = 0;
	m_srSelfMismatch = 0;
	m_ecmpSeed = m_id;
    m_rand = CreateObject<UniformRandomVariable>();
	m_node_type = 1;
	m_mmu = CreateObject<SwitchMmu>();
	for (uint32_t i = 0; i < pCnt; i++)
		for (uint32_t j = 0; j < pCnt; j++)
			for (uint32_t k = 0; k < qCnt; k++)
				m_bytes[i][j][k] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_txBytes[i] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_lastPktSize[i] = m_lastPktTs[i] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_u[i] = 0;
}

int SwitchNode::GetOutDev(Ptr<const Packet> p, CustomHeader &ch){
	// Source routing bypasses the ECMP table entirely: the packet's SRH
	// carries the *node id* of the next hop to reach at this position in the
	// path, chosen by the source. Resolve it to a local egress port via
	// m_srNextHop -- no hashing, no randomness, but (unlike an egress-port
	// segment) a lookup is unavoidable since a node id isn't inherently a
	// local port number.

	if (m_sourceRouting && ch.srh.present){
		// segs is a fixed array of SrHeader::maxSegments and ptr arrives off the
		// wire as a uint8, so an oversized or corrupted ptr would read past the
		// array into whatever follows it in CustomHeader. Drop instead: a garbage
		// value can collide with a real neighbour's node id and be forwarded,
		// which turns one bad packet into a forwarding loop.
		if (ch.srh.ptr >= SrHeader::maxSegments || ch.srh.ptr >= ch.srh.numSegments){
			m_srPtrOutOfRange++;
			return -1;
		}
		auto it = m_srNextHop.find(ch.srh.segs[ch.srh.ptr]);
		if (it == m_srNextHop.end())
			return -1; // segment doesn't name a direct neighbor of this switch
		return it->second;
	}

	// look up entries
	auto entry = m_rtTable.find(ch.dip);

	// no matching entry
	if (entry == m_rtTable.end())
		return -1;

	// entry found
	auto &nexthops = entry->second;

    uint32_t idx;
    if (m_packetSpraying) {
        // pick a random next hop
        idx = m_rand->GetInteger(0, nexthops.size() - 1);
    } else {
        idx = EcmpHash5Tuple(ch, m_ecmpSeed) % nexthops.size();
    }
	return nexthops[idx];
}

void SwitchNode::CheckAndSendPfc(uint32_t inDev, uint32_t qIndex){
    if (m_pfcEnabled) {
        Ptr<QbbNetDevice> device = DynamicCast<QbbNetDevice>(m_devices[inDev]);
        if (m_mmu->CheckShouldPause(inDev, qIndex)){
            device->SendPfc(qIndex, 0);
            m_mmu->SetPause(inDev, qIndex);
        }
    }
}
void SwitchNode::CheckAndSendResume(uint32_t inDev, uint32_t qIndex){
    if (m_pfcEnabled) {
        Ptr<QbbNetDevice> device = DynamicCast<QbbNetDevice>(m_devices[inDev]);
        if (m_mmu->CheckShouldResume(inDev, qIndex)){
            device->SendPfc(qIndex, 1);
            m_mmu->SetResume(inDev, qIndex);
        }
    }
}

void SwitchNode::SetTelemetryCounterCount(uint32_t n){
	m_telemetryCounters.assign(n, 0);
	m_telemetryCounting = (n > 0);
}

// Counts this packet against its flow's index at THIS switch. ch.srh.ptr is
// this switch's own position in the packet's full path on ingress -- GetOutDev
// consults segs[ptr] and only SendToDev advances it afterwards -- so
// tel.idx[srh.ptr] is this switch's own field, reachable with one array access
// and no search. Counted before admission control so it matches the host-side
// oracle's "expected to traverse" semantics rather than "successfully
// forwarded".
void SwitchNode::CountTelemetry(CustomHeader &ch){
	if (!ch.srh.present){
		return; // not source-routed: no ptr with which to index the fields
	}
	if (!ch.tel.present){
		m_telemetryNoHeader++;
		return;
	}
	// The segment list carries the full path and ptr starts at 1, so this switch
	// sits at path position ptr-1 and its own telemetry field is idx[ptr-1].
	// Its own node id is segs[ptr-1], which lets it verify the header really
	// describes the route the packet took -- a mismatch means the path the
	// sender predicted is not the one the packet is on.
	if (ch.srh.ptr < 1 || ch.srh.ptr > TelemetryHeader::maxHops ||
		ch.srh.ptr - 1 >= ch.tel.numFields){
		m_telemetryOutOfRange++;
		return;
	}
	const uint8_t myPos = ch.srh.ptr - 1;
	if (ch.srh.segs[myPos] != GetId()){
		m_srSelfMismatch++;
	}
	const uint16_t v = ch.tel.idx[myPos];
	if (v == TelemetryHeader::NO_INDEX){
		m_telemetryNoIndex++;
		return;
	}
	if (v >= m_telemetryCounters.size()){
		m_telemetryOutOfRange++;
		return;
	}
	m_telemetryCounters[v]++;
}

void SwitchNode::SendToDev(Ptr<Packet>p, CustomHeader &ch){
	if (m_telemetryCounting){
		CountTelemetry(ch);
	}
	ActiveMeasurement &am = ActiveMeasurement::Get();
	const bool isOppPkt = am.IsOpp() && ch.l3Prot == 0x11 && (ch.udp.seq & ActiveMeasurement::OPP_MARK);
	if (isOppPkt && !(ch.udp.seq & ActiveMeasurement::OPP_ACK_MARK)){
		OppTag tag;
		if (p->PeekPacketTag(tag)){
			if (tag.isPhase2 && !OppHasLoopAcl(tag.tokenId)){
				am.OppCountSwitchPacket(false);
				return; // Phase 2 ACL: unauthorized switch drops probe immediately
			}
			if (m_oppStateful){
				auto it = m_oppCache.find(tag.tokenId);
				if (it != m_oppCache.end() && tag.tokenSeq == it->second.seq
				    && !it->second.expired && tag.remHop != it->second.remHop){
					am.OppCountSwitchPacket(false);
					it->second.loop = true;
					return; // Forwarding loop detected even if next-hop lookup fails
				}
			}
		}
	}
	int idx = GetOutDev(p, ch);
	if (idx >= 0){
		NS_ASSERT_MSG(m_devices[idx]->IsLinkUp(), "The routing table look up should return link that is up");

		FlowIdTag t;
		p->PeekPacketTag(t);
		uint32_t inDev = t.GetFlowId();

		bool ssPrioritize = false;
		if (isOppPkt){
			if (ch.udp.seq & ActiveMeasurement::OPP_ACK_MARK){
				am.OppCountSwitchPacket(true);
				if (m_oppStateful){
					OppOnAck(p, ch, inDev);
					return;
				}
			} else {
				am.OppCountSwitchPacket(false);
				OppTag tag;
				if (m_oppStateful && !OppOnProbe(p, ch, inDev, idx))
					return;
				if (p->RemovePacketTag(tag)){
					tag.enqTime = Simulator::Now().GetNanoSeconds();
					p->AddPacketTag(tag);
				}
			}
		} else if (am.IsSs()){
			if (ch.l3Prot == ActiveMeasurement::SS_ANNOUNCE_PROTO)
				SsOnAnnounce(p, ch, inDev, idx);
			else if (ch.l3Prot == 0x11 && !(ch.udp.seq & ActiveMeasurement::OPP_MARK))
				ssPrioritize = SsOnData(p, ch, inDev, idx);
		}

		// Advance the SRH pointer to the next segment before forwarding, the
		// same raw-buffer-patch idiom used below for the INT header: no
		// header remove/re-add, just the one byte that changed written
		// straight into the packet's buffer.
		if (m_sourceRouting && ch.srh.present){
			uint8_t* buf = p->GetBuffer();
			SrHeader::AdvancePtrInPlace(&buf[PppHeader::GetStaticSize() + 20]);
		}

		// determine the qIndex
		uint32_t qIndex;
		if (ch.l3Prot == 0xFF || ch.l3Prot == 0xFE || ch.l3Prot == ActiveMeasurement::SS_ANNOUNCE_PROTO ||
		    (m_ackHighPrio && (ch.l3Prot == 0xFD || ch.l3Prot == 0xFC))){
			qIndex = 0;
		} else {
			qIndex = (ch.l3Prot == 0x06 ? 1 : ch.udp.pg); // if TCP, put to queue 1
		}
		const uint32_t inQ = qIndex;
		if (ssPrioritize && qIndex != 0)
			qIndex = am.cfg.ssPrioQueue;

		// The frontend budgets one protected RDMA priority per ordinary-switch port.
		NS_ABORT_MSG_IF(inQ != 0 && inQ != 3,
		                "Ordinary switches support only data priority 3 and control priority 0");

		// admission control
		if (inQ != 0){ //not highest priority
			if (m_mmu->CheckIngressAdmission(inDev, inQ, p->GetSize()) && m_mmu->CheckEgressAdmission(idx, qIndex, p->GetSize())){
				m_mmu->UpdateIngressAdmission(inDev, inQ, p->GetSize());
				m_mmu->UpdateEgressAdmission(idx, qIndex, p->GetSize());
			}else{
				return; // Drop
			}
			CheckAndSendPfc(inDev, inQ);
		}
		m_bytes[inDev][idx][qIndex] += p->GetSize();
		m_devices[idx]->SwitchSend(qIndex, p, ch);
	}else
	{
		return; // Drop
	}
}

uint32_t SwitchNode::PortPeer(uint32_t port){
	if (m_portPeer.size() != GetNDevices()){
		m_portPeer.assign(GetNDevices(), MeasLink::NONE);
		for (uint32_t i = 1; i < GetNDevices(); i++){
			Ptr<Channel> c = m_devices[i]->GetChannel();
			if (!c)
				continue;
			for (std::size_t k = 0; k < c->GetNDevices(); k++){
				Ptr<NetDevice> d = c->GetDevice(k);
				if (d != m_devices[i] && d->GetNode())
					m_portPeer[i] = d->GetNode()->GetId();
			}
		}
	}
	return port < m_portPeer.size() ? m_portPeer[port] : MeasLink::NONE;
}

void SwitchNode::OppAddLoopAcl(uint32_t tokenId){
	std::lock_guard<std::mutex> g(m_oppAclMutex);
	m_oppLoopAcl.insert(tokenId);
}

void SwitchNode::OppClearLoopAcl(uint32_t tokenId){
	std::lock_guard<std::mutex> g(m_oppAclMutex);
	m_oppLoopAcl.erase(tokenId);
}

bool SwitchNode::OppHasLoopAcl(uint32_t tokenId) const{
	std::lock_guard<std::mutex> g(m_oppAclMutex);
	return m_oppLoopAcl.count(tokenId) > 0;
}

void SwitchNode::ForwardGenerated(Ptr<Packet> p){
	CustomHeader ch(CustomHeader::L2_Header | CustomHeader::L3_Header | CustomHeader::L4_Header);
	ch.getInt = 1;
	p->PeekHeader(ch);
	int idx = GetOutDev(p, ch);
	if (idx < 0 || !m_devices[idx]->IsLinkUp())
		return;
	if (m_sourceRouting && ch.srh.present){
		uint8_t* buf = p->GetBuffer();
		SrHeader::AdvancePtrInPlace(&buf[PppHeader::GetStaticSize() + 20]);
	}
	p->AddPacketTag(FlowIdTag(idx));
	m_bytes[idx][idx][0] += p->GetSize();
	m_devices[idx]->SwitchSend(0, p, ch);
}

bool SwitchNode::IsStatelessPeer(uint32_t dev){
	Ptr<SwitchNode> peer = DynamicCast<SwitchNode>(NodeList::GetNode(PortPeer(dev)));
	return peer && !peer->IsOppStateful();
}
bool SwitchNode::OppOnProbe(Ptr<Packet> p, CustomHeader &ch, uint32_t inDev, int outDev){
	OppTag tag;
	if (!p->PeekPacketTag(tag) || !ch.srh.present || ch.srh.ptr < 1)
		return true;
	ActiveMeasurement &am = ActiveMeasurement::Get();
	std::vector<uint16_t> key;
	for (int k = int(ch.srh.ptr) - 2; k >= 0; k--)
		key.push_back(ch.srh.segs[k]);
	key.push_back(static_cast<uint16_t>(ActiveMeasurement::NodeIdOfIp(ch.sip)));

	size_t before = m_oppCache.size();
	OppEntry &e = m_oppCache[tag.tokenId];
	if (m_oppCache.size() != before)
		am.OppReportCacheSize(GetId(), m_oppCache.size());
	if (tag.tokenSeq > e.seq){
		Simulator::Cancel(e.exp);
		e.seq = tag.tokenSeq;
		e.remHop = tag.remHop;
		e.expired = false;
		e.loop = false;
		e.aggs.clear();
		e.sip = ch.sip;
		e.dip = ch.dip;
		e.sport = ch.udp.sport;
		e.dport = ch.udp.dport;
		e.exp = Simulator::Schedule(NanoSeconds(uint64_t(tag.remHop) * am.cfg.oppTExpireNs),
		                            &SwitchNode::OppExpire, this, tag.tokenId, tag.tokenSeq);
	} else if (tag.tokenSeq == e.seq && !e.expired){
		if (tag.remHop != e.remHop){
			e.loop = true;
			return false; // drop looping probe
		}
	} else {
		return false;
	}
	OppAgg &a = e.aggs[key];
	a.expect++;
	uint32_t beyond = MeasLink::NONE;
	if (uint32_t(ch.srh.ptr) + 1 < ch.srh.numSegments && IsStatelessPeer(outDev))
		beyond = ch.srh.segs[ch.srh.ptr + 1];
	a.pend[{uint32_t(outDev), beyond}]++;
	if (tag.prevQDelay >= a.maxQ){
		a.maxQ = tag.prevQDelay;
		a.cong = tag.prevLink;
	}
	return true;
}

void SwitchNode::OppOnAck(Ptr<Packet> p, CustomHeader &ch, uint32_t inDev){
	OppTag tag;
	if (!p->PeekPacketTag(tag) || !ch.srh.present)
		return;
	auto it = m_oppCache.find(tag.tokenId);
	if (it == m_oppCache.end())
		return;
	OppEntry &e = it->second;
	if (tag.tokenSeq != e.seq || e.expired)
		return;
	std::vector<uint16_t> key(ch.srh.segs + ch.srh.ptr, ch.srh.segs + ch.srh.numSegments);
	auto ait = e.aggs.find(key);
	if (ait == e.aggs.end() || ait->second.sent)
		return;
	OppAgg &a = ait->second;
	// this switch is segs[ptr - 1], the ACK came from segs[ptr - 2] (then segs[ptr - 3])
	const uint32_t beyond = (ch.srh.ptr >= 3 && IsStatelessPeer(inDev)) ? ch.srh.segs[ch.srh.ptr - 3] : MeasLink::NONE;
	uint32_t &pend = a.pend[{inDev, beyond}];
	pend -= std::min(pend, tag.covered);
	a.covered += tag.covered;
	a.acked += tag.acked;
	if (tag.maxQDelay >= a.maxQ){
		a.maxQ = tag.maxQDelay;
		a.cong = tag.congLink;
	}
	if (tag.faultyLink.Valid()){
		if (!a.faulty.Valid() || m_rand->GetValue() < 0.5){
			a.faulty = tag.faultyLink;
			a.faultyNext = tag.faultyNext;
		}
	}
	a.loop = a.loop || tag.loop;
	if (a.covered >= a.expect){
		OppEmitAck(tag.tokenId, key, a, e);
	}
}

void SwitchNode::OppEmitAck(uint32_t token, const std::vector<uint16_t> &key, OppAgg &a, OppEntry &e){
	ActiveMeasurement &am = ActiveMeasurement::Get();
	OppTag t;
	t.isAck = 1;
	t.tokenId = token;
	t.tokenSeq = e.seq;
	t.covered = a.expect;
	t.acked = a.acked;
	t.maxQDelay = a.maxQ;
	t.congLink = a.cong;
	t.faultyLink = a.faulty;
	t.faultyNext = a.faultyNext;
	t.loop = (a.loop || e.loop) ? 1 : 0;
	std::vector<uint16_t> segs;
	segs.push_back(static_cast<uint16_t>(GetId()));
	segs.insert(segs.end(), key.begin(), key.end());
	Ptr<Packet> p = ActiveMeasurement::BuildUdpPacket(e.dip, e.sip, e.dport, e.sport, am.cfg.ackPg,
	        ActiveMeasurement::OPP_MARK | ActiveMeasurement::OPP_ACK_MARK, segs, am.cfg.oppProbeSize);
	p->AddPacketTag(t);
	a.sent = true;
	ForwardGenerated(p);
}

void SwitchNode::OppExpire(uint32_t token, uint32_t seq){
	auto it = m_oppCache.find(token);
	if (it == m_oppCache.end())
		return;
	OppEntry &e = it->second;
	if (e.seq != seq || e.expired)
		return;
	e.expired = true;
	for (auto &kv : e.aggs){
		OppAgg &a = kv.second;
		if (a.sent)
			continue;
		std::vector<std::pair<uint32_t, uint32_t>> missing;
		for (auto &pp : a.pend)
			if (pp.second > 0)
				missing.push_back(pp.first);
		if (!missing.empty()){
			const auto &m = missing[m_rand->GetInteger(0, missing.size() - 1)];
			a.faulty = MeasLink(GetId(), PortPeer(m.first));
			a.faultyNext = m.second;
		}
		a.covered = a.expect;
		OppEmitAck(token, kv.first, a, e);
	}
	e.aggs.clear();
}

void SwitchNode::SsOnAnnounce(Ptr<Packet> p, CustomHeader &ch, uint32_t inDev, int outDev){
	SsAnnounceTag a;
	if (!p->PeekPacketTag(a))
		return;
	ActiveMeasurement &am = ActiveMeasurement::Get();
	const uint32_t srcHost = ActiveMeasurement::NodeIdOfIp(ch.sip);
	const uint32_t dstHost = ActiveMeasurement::NodeIdOfIp(ch.dip);
	if (PortPeer(inDev) == srcHost){
		std::set<uint32_t> dl = am.LastSwitches(GetId(), dstHost);
		if (!dl.empty() && !dl.count(GetId())){
			SsPending f;
			f.key = a.key;
			f.dstLeaf = *dl.begin();
			m_ssAvail.insert(f.dstLeaf);
			m_ssPending[a.key] = f;
			if (!m_ssResetArmed){
				m_ssResetArmed = true;
				Simulator::Schedule(MicroSeconds(am.cfg.ssResetUs), &SwitchNode::SsReset, this);
			}
			if (!m_ssBusy)
				SsTrySelect();
		}
	}
	if (outDev >= 0 && PortPeer(outDev) == dstHost){
		am.SsAnnounceAtDstLeaf(GetId(), a);
	}
}

bool SwitchNode::SsOnData(Ptr<Packet> p, CustomHeader &ch, uint32_t inDev, int outDev){
	ActiveMeasurement &am = ActiveMeasurement::Get();
	bool prio = false;
	SsFlowTag ft;
	if (!p->PeekPacketTag(ft))
		return false;
	MeasFlowKey k;
	k.sip = ch.sip;
	k.dip = ch.dip;
	k.sport = ch.udp.sport;
	k.dport = ch.udp.dport;
	k.flow = ft.flow;
	if (PortPeer(inDev) == ActiveMeasurement::NodeIdOfIp(ch.sip)){
		if (m_ssHasCur && k == m_ssCur.key){
			if (outDev >= 0){
				Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(m_devices[outDev]);
				if (dev && (dev->IsPaused(3) || dev->IsPaused(am.cfg.ssPrioQueue)))
					am.SsDiscardFlow(m_ssCur.key, "pfc");
			}
			SsMarkTag m;
			if (!p->PeekPacketTag(m)){
				m.srcLeaf = GetId();
				m.origPg = static_cast<uint8_t>(ch.udp.pg);
				m.prioritized = am.cfg.ssPrioritize;
				p->AddPacketTag(m);
			}
			prio = am.cfg.ssPrioritize;
			if (ft.last && !m_ssCurDone){
				m_ssCurDone = true;
				m_ssCovered.insert(m_ssCur.dstLeaf);
				am.SsSelect(GetId(), 0);
				am.SsEvent(GetId(), "INSTANCE_END", m_ssCur.key, m_ssCur.dstLeaf);
				Simulator::Schedule(MicroSeconds(am.cfg.periodUs), &SwitchNode::SsAfterPeriod, this);
			}
		} else if (!m_ssPending.empty()){
			auto it = m_ssPending.find(k);
			if (it != m_ssPending.end())
				m_ssPending.erase(it);
		}
	}
	if (outDev >= 0 && PortPeer(outDev) == ActiveMeasurement::NodeIdOfIp(ch.dip)){
		SsMarkTag m;
		if (p->RemovePacketTag(m))
			am.SsCount(GetId(), PortPeer(inDev), k, ft.last);
	}
	return prio;
}

void SwitchNode::SsTrySelect(){
	ActiveMeasurement &am = ActiveMeasurement::Get();
	if (m_ssBusy || !am.InWindow())
		return;
	if (m_ssTarget == MeasLink::NONE){
		std::set<uint32_t> cand;
		for (uint32_t d : m_ssAvail)
			if (!m_ssCovered.count(d))
				cand.insert(d);
		if (cand.empty())
			return;
		m_ssTarget = *cand.begin();
	}
	auto pick = m_ssPending.end();
	for (auto it = m_ssPending.begin(); it != m_ssPending.end(); ++it)
		if (it->second.dstLeaf == m_ssTarget && (pick == m_ssPending.end() || it->first.flow < pick->first.flow))
			pick = it;
	if (pick != m_ssPending.end()){
		auto it = pick;
		m_ssCur = it->second;
		m_ssPending.erase(it);
		m_ssHasCur = true;
		m_ssCurDone = false;
		m_ssBusy = true;
		m_ssTarget = MeasLink::NONE;
		am.SsSelect(GetId(), m_ssCur.key.flow);
		am.SsEvent(GetId(), "SELECT", m_ssCur.key, m_ssCur.dstLeaf);
		return;
	}
}

void SwitchNode::SsAfterPeriod(){
	m_ssBusy = false;
	SsTrySelect();
}

void SwitchNode::SsReset(){
	ActiveMeasurement &am = ActiveMeasurement::Get();
	m_ssAvail.clear();
	m_ssCovered.clear();
	m_ssTarget = MeasLink::NONE;
	for (auto &kv : m_ssPending)
		m_ssAvail.insert(kv.second.dstLeaf);
	if (m_ssBusy && m_ssHasCur && !m_ssCurDone){
		m_ssCurDone = true;
		m_ssBusy = false;
		am.SsSelect(GetId(), 0);
	}
	m_ssResetArmed = !m_ssPending.empty() || m_ssBusy;
	if (m_ssResetArmed)
		Simulator::Schedule(MicroSeconds(am.cfg.ssResetUs), &SwitchNode::SsReset, this);
	if (!m_ssBusy)
		SsTrySelect();
}

// ECMP on the standard 5-tuple: source IP, destination IP, protocol, and the
// L4 ports when the packet has them (zero otherwise). The simulator's ACK and
// NACK (0xFC/0xFD) stand for RoCEv2 ACKs, which are UDP on the wire.
uint32_t SwitchNode::EcmpHash5Tuple(const CustomHeader& ch, uint32_t seed) {
	uint8_t key[13] = {};
	uint8_t proto = ch.l3Prot;
	uint16_t sport = 0, dport = 0;
	if (ch.l3Prot == 0x6) {
		sport = ch.tcp.sport;
		dport = ch.tcp.dport;
	} else if (ch.l3Prot == 0x11) {
		sport = ch.udp.sport;
		dport = ch.udp.dport;
	} else if (ch.l3Prot == 0xFC || ch.l3Prot == 0xFD) {
		proto = 0x11;
		sport = ch.ack.sport;
		dport = ch.ack.dport;
	}
	memcpy(key, &ch.sip, 4);
	memcpy(key + 4, &ch.dip, 4);
	key[8] = proto;
	memcpy(key + 9, &sport, 2);
	memcpy(key + 11, &dport, 2);
	return EcmpHash(key, sizeof(key), seed);
}

uint32_t SwitchNode::EcmpHash(const uint8_t* key, size_t len, uint32_t seed) {
  uint32_t h = seed;
  if (len > 3) {
    const uint32_t* key_x4 = (const uint32_t*) key;
    size_t i = len >> 2;
    do {
      uint32_t k = *key_x4++;
      k *= 0xcc9e2d51;
      k = (k << 15) | (k >> 17);
      k *= 0x1b873593;
      h ^= k;
      h = (h << 13) | (h >> 19);
      h += (h << 2) + 0xe6546b64;
    } while (--i);
    key = (const uint8_t*) key_x4;
  }
  if (len & 3) {
    size_t i = len & 3;
    uint32_t k = 0;
    key = &key[i - 1];
    do {
      k <<= 8;
      k |= *key--;
    } while (--i);
    k *= 0xcc9e2d51;
    k = (k << 15) | (k >> 17);
    k *= 0x1b873593;
    h ^= k;
  }
  h ^= len;
  h ^= h >> 16;
  h *= 0x85ebca6b;
  h ^= h >> 13;
  h *= 0xc2b2ae35;
  h ^= h >> 16;
  return h;
}

void SwitchNode::SetEcmpSeed(uint32_t seed){
	m_ecmpSeed = seed;
}

void SwitchNode::AddTableEntry(Ipv4Address &dstAddr, uint32_t intf_idx){
	uint32_t dip = dstAddr.Get();
	m_rtTable[dip].push_back(intf_idx);
}

void SwitchNode::AddSrNextHopEntry(uint32_t neighborNodeId, uint32_t intf_idx){
	m_srNextHop[neighborNodeId] = intf_idx;
}

void SwitchNode::ClearTable(){
	m_rtTable.clear();
}

// This function can only be called in switch mode
bool SwitchNode::SwitchReceiveFromDevice(Ptr<NetDevice> device, Ptr<Packet> packet, CustomHeader &ch){
    Simulator::Schedule(NanoSeconds(m_forwardDelay*1000), &SwitchNode::SendToDev, this, packet, ch);
	return true;
}

void SwitchNode::SwitchNotifyDequeue(uint32_t ifIndex, uint32_t qIndex, Ptr<Packet> p){
	FlowIdTag t;
	p->PeekPacketTag(t);
	ActiveMeasurement &am = ActiveMeasurement::Get();
	if (am.IsOpp()){
		OppTag tag;
		if (p->PeekPacketTag(tag) && !tag.isAck){
			p->RemovePacketTag(tag);
			uint64_t qdelay = Simulator::Now().GetNanoSeconds() - tag.enqTime;
			if (m_oppStateful || qdelay >= tag.prevQDelay){
				tag.prevQDelay = qdelay;
				tag.prevLink = MeasLink(GetId(), PortPeer(ifIndex));
			}
			if (tag.remHop > 0)
				tag.remHop--;
			p->AddPacketTag(tag);
		}
	}
	if (qIndex != 0){
		uint32_t inDev = t.GetFlowId();
		uint32_t inQ = qIndex;
		if (am.IsSs() && qIndex == am.cfg.ssPrioQueue){
			SsMarkTag m;
			if (p->PeekPacketTag(m))
				inQ = m.origPg;
		}
		m_mmu->RemoveFromIngressAdmission(inDev, inQ, p->GetSize());
		m_mmu->RemoveFromEgressAdmission(ifIndex, qIndex, p->GetSize());
		m_bytes[inDev][ifIndex][qIndex] -= p->GetSize();
		if (m_ecnEnabled){
			bool egressCongested = m_mmu->ShouldSendCN(ifIndex, qIndex);
			if (egressCongested){
				PppHeader ppp;
				Ipv4Header h;
				p->RemoveHeader(ppp);
				p->RemoveHeader(h);
				h.SetEcn((Ipv4Header::EcnType)0x03);
				p->AddHeader(h);
				p->AddHeader(ppp);
			}
		}
		//CheckAndSendPfc(inDev, qIndex);
		CheckAndSendResume(inDev, inQ);
	}
	if (1){
		uint8_t* buf = p->GetBuffer();
		// Locate the UDP header, walking the extension-header chain that
		// source routing and telemetry put between the IPv4 and L4 headers.
		// Without this, such a packet's IP protocol byte reads as a sentinel
		// (not 0x11) and this whole block silently stops firing, breaking
		// HPCC/PINT INT telemetry (cc_mode 3/10) for that traffic. Each
		// header's own nextHeader byte, at its first byte, names what follows.
		uint32_t udpOffset = PppHeader::GetStaticSize() + 20; // right after ppp+ip
		bool isUdp = false;
		uint8_t nextProto = buf[PppHeader::GetStaticSize() + 9];
		if (nextProto == 0x11){ // plain udp, no extension headers
			isUdp = true;
		} else if (m_sourceRouting && nextProto == SrHeader::PROTO_NUMBER){
			nextProto = buf[udpOffset]; // the SRH's own nextHeader
			udpOffset += SrHeader::GetStaticSize();
			if (nextProto == TelemetryHeader::PROTO_NUMBER){
				nextProto = buf[udpOffset]; // the telemetry header's own nextHeader
				udpOffset += TelemetryHeader::GetStaticSize();
			}
			isUdp = (nextProto == 0x11);
		}
		if (isUdp){
			IntHeader *ih = (IntHeader*)&buf[udpOffset + 8 + 6]; // ppp, ip, (srh), (tel), udp, SeqTs, INT
			Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(m_devices[ifIndex]);
			if (m_ccMode == 3){ // HPCC
				ih->PushHop(Simulator::Now().GetTimeStep(), m_txBytes[ifIndex], dev->GetQueue()->GetNBytesTotal(), dev->GetDataRate().GetBitRate());
			}else if (m_ccMode == 10){ // HPCC-PINT
				uint64_t t = Simulator::Now().GetTimeStep();
				uint64_t dt = t - m_lastPktTs[ifIndex];
				if (dt > m_maxRtt)
					dt = m_maxRtt;
				uint64_t B = dev->GetDataRate().GetBitRate() / 8; //Bps
				uint64_t qlen = dev->GetQueue()->GetNBytesTotal();
				double newU;

				/**************************
				 * approximate calc
				 *************************/
				int b = 20, m = 16, l = 20; // see log2apprx's paremeters
				int sft = logres_shift(b,l);
				double fct = 1<<sft; // (multiplication factor corresponding to sft)
				double log_T = log2(m_maxRtt)*fct; // log2(T)*fct
				double log_B = log2(B)*fct; // log2(B)*fct
				double log_1e9 = log2(1e9)*fct; // log2(1e9)*fct
				double qterm = 0;
				double byteTerm = 0;
				double uTerm = 0;
				if ((qlen >> 8) > 0){
					int log_dt = log2apprx(dt, b, m, l); // ~log2(dt)*fct
					int log_qlen = log2apprx(qlen >> 8, b, m, l); // ~log2(qlen / 256)*fct
					qterm = pow(2, (
								log_dt + log_qlen + log_1e9 - log_B - 2*log_T
								)/fct
							) * 256;
					// 2^((log2(dt)*fct+log2(qlen/256)*fct+log2(1e9)*fct-log2(B)*fct-2*log2(T)*fct)/fct)*256 ~= dt*qlen*1e9/(B*T^2)
				}
				if (m_lastPktSize[ifIndex] > 0){
					int byte = m_lastPktSize[ifIndex];
					int log_byte = log2apprx(byte, b, m, l);
					byteTerm = pow(2, (
								log_byte + log_1e9 - log_B - log_T
								)/fct
							);
					// 2^((log2(byte)*fct+log2(1e9)*fct-log2(B)*fct-log2(T)*fct)/fct) ~= byte*1e9 / (B*T)
				}
				if (m_maxRtt > dt && m_u[ifIndex] > 0){
					int log_T_dt = log2apprx(m_maxRtt - dt, b, m, l); // ~log2(T-dt)*fct
					int log_u = log2apprx(int(round(m_u[ifIndex] * 8192)), b, m, l); // ~log2(u*512)*fct
					uTerm = pow(2, (
								log_T_dt + log_u - log_T
								)/fct
							) / 8192;
					// 2^((log2(T-dt)*fct+log2(u*512)*fct-log2(T)*fct)/fct)/512 = (T-dt)*u/T
				}
				newU = qterm+byteTerm+uTerm;

				#if 0
				/**************************
				 * accurate calc
				 *************************/
				double weight_ewma = double(dt) / m_maxRtt;
				double u;
				if (m_lastPktSize[ifIndex] == 0)
					u = 0;
				else{
					double txRate = m_lastPktSize[ifIndex] / double(dt); // B/ns
					u = (qlen / m_maxRtt + txRate) * 1e9 / B;
				}
				newU = m_u[ifIndex] * (1 - weight_ewma) + u * weight_ewma;
				printf(" %lf\n", newU);
				#endif

				/************************
				 * update PINT header
				 ***********************/
				uint16_t power = Pint::encode_u(newU);
				if (power > ih->GetPower())
					ih->SetPower(power);

				m_u[ifIndex] = newU;
			}
		}
	}
	m_txBytes[ifIndex] += p->GetSize();
	m_lastPktSize[ifIndex] = p->GetSize();
	m_lastPktTs[ifIndex] = Simulator::Now().GetTimeStep();
}

int SwitchNode::logres_shift(int b, int l){
	static int data[] = {0,0,1,2,2,3,3,3,3,4,4,4,4,4,4,4,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5};
	return l - data[b];
}

int SwitchNode::log2apprx(int x, int b, int m, int l){
	int x0 = x;
	int msb = int(log2(x)) + 1;
	if (msb > m){
		x = (x >> (msb - m) << (msb - m));
		#if 0
		x += + (1 << (msb - m - 1));
		#else
		int mask = (1 << (msb-m)) - 1;
		if ((x0 & mask) > (rand() & mask))
			x += 1<<(msb-m);
		#endif
	}
	return int(log2(x) * (1<<logres_shift(b, l)));
}

// for monitor
/**
 * outoput format:
 * time, sw_id, port_id, q_id, qlen, port_len
*/
void SwitchNode::PrintSwitchQlen(FILE* qlen_output){
	uint32_t n_dev = this->GetNDevices();
	for(uint32_t i = 1; i < n_dev; ++i){
		uint64_t port_len = 0;
		for(uint32_t j=0; j < qCnt; ++j){
			port_len += m_mmu->egress_bytes[i][j];
		}
		if(port_len == last_port_qlen[i]){
			continue;
		}
		for(uint32_t j=0; j < qCnt; ++j){
			fprintf(qlen_output, "%lu, %u, %u, %u, %lu, %lu\n", Simulator::Now().GetTimeStep(), m_id, i, j, m_mmu->egress_bytes[i][j], port_len);
			fflush(qlen_output);
		}
		last_port_qlen[i] = port_len;
	}		
}

/**
 * outoput format:
 * time, sw_id, port_id, bandwidth
*/
void SwitchNode::PrintSwitchBw(FILE* bw_output, uint32_t bw_mon_interval){
	uint32_t n_dev = this->GetNDevices();
	for(uint32_t i = 1; i < n_dev; ++i){
		if(last_txBytes[i] == m_txBytes[i]){
			continue;
		}
		double bw = (m_txBytes[i] - last_txBytes[i]) * 8 * 1e6 / bw_mon_interval; // bit/s
		bw = bw*1.0 / 1e9; // Gbps
		fprintf(bw_output, "%lu, %u, %u, %f\n", Simulator::Now().GetTimeStep(), m_id, i, bw);
		fflush(bw_output);
		last_txBytes[i] = m_txBytes[i];
	}	
}

} /* namespace ns3 */
