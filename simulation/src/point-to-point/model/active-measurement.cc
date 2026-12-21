#include "active-measurement.h"

#include "ppp-header.h"
#include "rdma-driver.h"
#include "rdma-hw.h"
#include "switch-node.h"

#include "ns3/custom-header.h"
#include "ns3/ipv4-header.h"
#include "ns3/log.h"
#include "ns3/node-list.h"
#include "ns3/simple-seq-ts-header.h"
#include "ns3/simulator.h"
#include "ns3/sr-header.h"
#include "ns3/udp-header.h"

#include <algorithm>
#include <sstream>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("ActiveMeasurement");

NS_OBJECT_ENSURE_REGISTERED(OppTag);

static void
WriteLink(TagBuffer& i, const MeasLink& l)
{
    i.WriteU32(l.from);
    i.WriteU32(l.to);
}

static MeasLink
ReadLink(TagBuffer& i)
{
    MeasLink l;
    l.from = i.ReadU32();
    l.to = i.ReadU32();
    return l;
}

TypeId
OppTag::GetTypeId(void)
{
    static TypeId tid = TypeId("ns3::OppTag").SetParent<Tag>().AddConstructor<OppTag>();
    return tid;
}

TypeId
OppTag::GetInstanceTypeId(void) const
{
    return GetTypeId();
}

uint32_t
OppTag::GetSerializedSize(void) const
{
    // isAck(1) + isPhase2(1) + tokenId(4) + tokenSeq(4) + remHop(1) + prevQDelay(8) + prevLink(8)
    // + enqTime(8) + covered(4) + acked(4) + maxQDelay(8) + congLink(8) + faultyLink(8)
    // + faultyNext(4) + loop(1) = 72 bytes
    return 1 + 1 + 4 + 4 + 1 + 8 + 8 + 8 + 4 + 4 + 8 + 8 + 8 + 4 + 1;
}

void
OppTag::Serialize(TagBuffer i) const
{
    i.WriteU8(isAck);
    i.WriteU8(isPhase2);
    i.WriteU32(tokenId);
    i.WriteU32(tokenSeq);
    i.WriteU8(remHop);
    i.WriteU64(prevQDelay);
    WriteLink(i, prevLink);
    i.WriteU64(enqTime);
    i.WriteU32(covered);
    i.WriteU32(acked);
    i.WriteU64(maxQDelay);
    WriteLink(i, congLink);
    WriteLink(i, faultyLink);
    i.WriteU32(faultyNext);
    i.WriteU8(loop);
}

void
OppTag::Deserialize(TagBuffer i)
{
    isAck = i.ReadU8();
    isPhase2 = i.ReadU8();
    tokenId = i.ReadU32();
    tokenSeq = i.ReadU32();
    remHop = i.ReadU8();
    prevQDelay = i.ReadU64();
    prevLink = ReadLink(i);
    enqTime = i.ReadU64();
    covered = i.ReadU32();
    acked = i.ReadU32();
    maxQDelay = i.ReadU64();
    congLink = ReadLink(i);
    faultyLink = ReadLink(i);
    faultyNext = i.ReadU32();
    loop = i.ReadU8();
}

void
OppTag::Print(std::ostream& os) const
{
    os << (isAck ? "OPP-ACK" : (isPhase2 ? "OPP-PROBE-P2" : "OPP-PROBE"))
       << " tok=" << tokenId << " seq=" << tokenSeq;
}

static Ptr<RdmaHw>
RdmaOf(uint32_t node)
{
    Ptr<RdmaDriver> d = NodeList::GetNode(node)->GetObject<RdmaDriver>();
    return d ? d->m_rdma : nullptr;
}

static uint32_t
TypeOf(uint32_t node)
{
    return NodeList::GetNode(node)->GetNodeType();
}

static std::string
LinkStr(const MeasLink& l)
{
    if (!l.Valid())
        return "-,-";
    return std::to_string(l.from) + "," + std::to_string(l.to);
}

static std::string
FlowStr(const MeasFlowKey& k)
{
    std::ostringstream os;
    os << ActiveMeasurement::NodeIdOfIp(k.sip) << "," << ActiveMeasurement::NodeIdOfIp(k.dip) << ","
       << k.sport << "," << k.dport;
    return os.str();
}

ActiveMeasurement&
ActiveMeasurement::Get()
{
    static ActiveMeasurement inst;
    return inst;
}

Ptr<Packet>
ActiveMeasurement::BuildUdpPacket(uint32_t sip,
                                  uint32_t dip,
                                  uint16_t sport,
                                  uint16_t dport,
                                  uint16_t pg,
                                  uint64_t seq,
                                  const std::vector<uint16_t>& segs,
                                  uint32_t wireSize)
{
    const uint32_t hdr = CustomHeader::GetStaticWholeHeaderSize();
    Ptr<Packet> p = Create<Packet>(wireSize > hdr ? wireSize - hdr : 0);
    SimpleSeqTsHeader st;
    st.SetSeq(seq);
    st.SetPG(pg);
    p->AddHeader(st);
    UdpHeader udp;
    udp.SetSourcePort(sport);
    udp.SetDestinationPort(dport);
    p->AddHeader(udp);
    uint8_t proto = 0x11;
    if (segs.size() >= 2)
    {
        SrHeader srh;
        srh.SetNextHeader(0x11);
        srh.SetPtr(1);
        srh.SetSegments(segs);
        p->AddHeader(srh);
        proto = SrHeader::PROTO_NUMBER;
    }
    Ipv4Header ip;
    ip.SetSource(Ipv4Address(sip));
    ip.SetDestination(Ipv4Address(dip));
    ip.SetProtocol(proto);
    ip.SetPayloadSize(p->GetSize());
    ip.SetTtl(64);
    ip.SetTos(0);
    ip.SetIdentification(0);
    p->AddHeader(ip);
    PppHeader ppp;
    ppp.SetProtocol(0x0021);
    p->AddHeader(ppp);
    return p;
}

void
ActiveMeasurement::Setup(const std::string& outFile, const std::string& reportFile)
{
    if (!IsOpp())
        return;
    NS_ABORT_MSG_IF(!topo, "ActiveMeasurement: no topology services registered");
    m_out = fopen(outFile.c_str(), "w");
    m_rep = fopen(reportFile.c_str(), "w");
    NS_ABORT_MSG_IF(!m_out || !m_rep, "ActiveMeasurement: cannot open output files");

    fprintf(m_rep, "time_ns,detector,event,a,b,detail\n");
    fprintf(m_out,
            "type,time_ns,round,src,dst,sport,dport,token,seq,paths,acked_paths,rtt_ns,"
            "max_qdelay_ns,cong_from,cong_to,faulty_from,faulty_to,faulty_next,loop,status\n");
    std::set<uint32_t> filterSrcs;
    for (const auto& pair : cfg.oppPairs)
    {
        NS_ABORT_MSG_IF(pair.first >= NodeList::GetNNodes() || TypeOf(pair.first) != 0,
                        "ActiveMeasurement: OPP_PAIRS src " << pair.first << " is not a valid host");
        NS_ABORT_MSG_IF(pair.second >= NodeList::GetNNodes() || TypeOf(pair.second) != 0,
                        "ActiveMeasurement: OPP_PAIRS dst " << pair.second << " is not a valid host");
        NS_ABORT_MSG_IF(pair.first == pair.second,
                        "ActiveMeasurement: OPP_PAIRS src and dst must differ (" << pair.first << ")");
        filterSrcs.insert(pair.first);
    }
    for (uint32_t i = 0; i < NodeList::GetNNodes(); i++)
    {
        Ptr<Node> node = NodeList::GetNode(i);
        if (node->GetNodeType() != 0)
            continue;
        if (!filterSrcs.empty() && !filterSrcs.count(i))
            continue;
        Ptr<RdmaHw> hw = RdmaOf(i);
        if (!hw)
            continue;
        for (uint32_t nic = 0; nic < hw->m_nic.size(); nic++)
        {
            uint32_t peer = hw->GetPeerNodeIdOfNic(nic);
            if (peer == UINT32_MAX || TypeOf(peer) != 1)
                continue;
            OppRack& r = m_racks[peer];
            r.tor = peer;
            if (std::find(r.hosts.begin(), r.hosts.end(), i) == r.hosts.end())
                r.hosts.push_back(i);
        }
    }
    for (auto& e : m_racks)
        Simulator::ScheduleWithContext(e.first,
                                       MicroSeconds(cfg.startUs),
                                       &ActiveMeasurement::OppStartRound,
                                       this,
                                       e.first);
    const uint32_t probeBytes =
        BuildUdpPacket(0, 0, 0, 0, 0, OPP_MARK, {}, cfg.oppProbeSize)->GetSize();
    std::cout << "active measurement: OPP over SRv6 on " << m_racks.size()
              << " racks, period " << cfg.periodUs << " us after each round, start "
              << cfg.startUs << " us; probe/ACK " << probeBytes << " B + "
              << SrHeader::GetStaticSize() << " B SRv6 segment list";
    if (!cfg.oppPairs.empty())
        std::cout << "; filtered to " << cfg.oppPairs.size() << " (src,dst) pair(s)";
    std::cout << std::endl;
    fflush(m_out);
    fflush(m_rep);
}

void
ActiveMeasurement::OppReportCacheSize(uint32_t sw, uint32_t entries)
{
    std::lock_guard<std::mutex> g(m_mutex);
    uint32_t& v = m_oppCachePeak[sw];
    v = std::max(v, entries);
}

void
ActiveMeasurement::Finish()
{
    if (!IsOpp() || !m_out)
        return;
    std::lock_guard<std::mutex> g(m_mutex);
    uint32_t maxE = 0;
    uint64_t sumE = 0;
    for (auto& e : m_oppCachePeak)
    {
        maxE = std::max(maxE, e.second);
        sumE += e.second;
    }
    uint64_t rounds = 0;
    for (auto& r : m_racks)
        rounds += r.second.round;
    std::ostringstream os;
    os << "OPP summary: rounds=" << rounds << " tasks=" << m_oppTasksDone
       << " probes_injected=" << m_oppProbes << " host_acks=" << m_oppAcksHost
       << " probe_switch_hops=" << m_oppSwitchProbes.load(std::memory_order_relaxed)
       << " ack_switch_hops=" << m_oppSwitchAcks.load(std::memory_order_relaxed)
       << " op_cache_entries_max=" << maxE << " op_cache_switches=" << m_oppCachePeak.size()
       << " op_cache_entries_avg="
       << (m_oppCachePeak.empty() ? 0.0 : double(sumE) / m_oppCachePeak.size());
    std::cout << "active measurement: " << os.str() << std::endl;
    fprintf(m_rep, "%lu,OPP,SUMMARY,-,-,%s\n", m_lastNs, os.str().c_str());
    fclose(m_out);
    fclose(m_rep);
    m_out = m_rep = nullptr;
    for (const auto& pair : cfg.oppPairs)
    {
        NS_ABORT_MSG_IF(!m_oppPairsSeen.count(pair),
                        "ActiveMeasurement: OPP_PAIRS (" << pair.first << ", " << pair.second
                                                         << ") has no matching QP");
    }
}

bool
ActiveMeasurement::HostReceive(RdmaHw* hw, Ptr<Packet> p, CustomHeader& ch)
{
    if (ch.l3Prot != 0x11 || !(ch.udp.seq & OPP_MARK))
        return false;
    OppTag t;
    if (!p->PeekPacketTag(t))
        return true;
    const uint32_t host = hw->m_node->GetId();
    if (!t.isAck)
    {
        if (!ch.srh.present || ch.srh.numSegments < 2)
            return true;
        std::vector<uint16_t> rev;
        for (int k = int(ch.srh.numSegments) - 2; k >= 0; k--)
            rev.push_back(ch.srh.segs[k]);
        rev.push_back(static_cast<uint16_t>(NodeIdOfIp(ch.sip)));
        OppTag a;
        a.isAck = 1;
        a.tokenId = t.tokenId;
        a.tokenSeq = t.tokenSeq;
        a.covered = 1;
        a.acked = 1;
        a.maxQDelay = t.prevQDelay;
        a.congLink = t.prevLink;
        Ptr<Packet> ack = BuildUdpPacket(ch.dip,
                                         ch.sip,
                                         ch.udp.dport,
                                         ch.udp.sport,
                                         cfg.ackPg,
                                         OPP_MARK | OPP_ACK_MARK,
                                         rev,
                                         cfg.oppProbeSize);
        ack->AddPacketTag(a);
        Simulator::Schedule(NanoSeconds(cfg.oppHostDelayNs),
                            &ActiveMeasurement::OppReplyAck,
                            this,
                            host,
                            ack,
                            uint32_t(rev[0]));
        return true;
    }
    std::lock_guard<std::mutex> g(m_mutex);
    m_oppAcksHost++;
    OppTaskDone(t.tokenId, t.tokenSeq, &t);
    return true;
}

void
ActiveMeasurement::OppReplyAck(uint32_t host, Ptr<Packet> ack, uint32_t peer)
{
    Ptr<RdmaHw> hw = RdmaOf(host);
    uint32_t nic = hw->GetNicIdxByPeer(peer);
    if (nic == UINT32_MAX)
        return;
    hw->SendMeasPacket(ack, nic, cfg.ackPg);
}

uint32_t
ActiveMeasurement::OppGroup(uint32_t srcTor, uint32_t dstTor)
{
    auto key = std::make_pair(srcTor, dstTor);
    auto it = m_groupId.find(key);
    if (it != m_groupId.end())
        return it->second;
    uint32_t g = m_groupTokens.size();
    m_groupId[key] = g;
    uint32_t m = (srcTor == dstTor) ? cfg.oppMIntra : cfg.oppMInter;
    std::vector<uint32_t> toks;
    for (uint32_t k = 0; k < std::max<uint32_t>(m, 1); k++)
    {
        toks.push_back(m_tokenSeq.size());
        m_tokenSeq.push_back(0);
    }
    m_groupTokens.push_back(toks);
    return g;
}

void
ActiveMeasurement::OppStartRound(uint32_t tor)
{
    std::lock_guard<std::mutex> g(m_mutex);
    if (Simulator::Now().GetMicroSeconds() > cfg.endUs)
        return;
    OppRack& r = m_racks[tor];
    r.round++;
    r.start = Simulator::Now();
    r.queue.clear();
    r.pool.clear();
    r.tasks = r.outstanding = 0;
    r.ok = r.loss = r.cong = r.loops = 0;

    std::set<uint32_t> groups;
    for (uint32_t host : r.hosts)
    {
        Ptr<RdmaHw> hw = RdmaOf(host);
        std::vector<Ptr<RdmaQueuePair>> qps;
        for (auto& kv : hw->m_qpMap)
            qps.push_back(kv.second);
        std::sort(qps.begin(), qps.end(), [](const Ptr<RdmaQueuePair>& a, const Ptr<RdmaQueuePair>& b) {
            return a->dip.Get() != b->dip.Get() ? a->dip.Get() < b->dip.Get() : a->sport < b->sport;
        });
        for (auto& qp : qps)
        {
            uint32_t nic;
            try
            {
                nic = hw->GetNicIdxOfQp(qp);
            }
            catch (...)
            {
                continue;
            }
            if (hw->GetPeerNodeIdOfNic(nic) != tor)
                continue;
            OppTask t;
            t.host = host;
            t.nic = nic;
            t.firstHop = tor;
            t.dstHost = NodeIdOfIp(qp->dip.Get());
            if (!cfg.oppPairs.empty())
            {
                if (!cfg.oppPairs.count({host, t.dstHost}))
                    continue;
                m_oppPairsSeen.insert({host, t.dstHost});
            }
            auto paths = topo->Paths(tor, t.dstHost);
            if (paths.empty())
                continue;
            t.dstTor = paths[0][paths[0].size() - 2];
            t.group = OppGroup(tor, t.dstTor);
            t.key.sip = qp->sip.Get();
            t.key.dip = qp->dip.Get();
            t.key.sport = qp->sport;
            t.key.dport = qp->dport;
            t.pg = qp->m_pg;
            r.queue[host][t.group].push_back(t);
            groups.insert(t.group);
            r.tasks++;
        }
    }
    r.outstanding = r.tasks;
    fprintf(m_rep, "%lu,OPP,ROUND_START,%u,%lu,tasks=%u\n", Simulator::Now().GetNanoSeconds(), tor,
            r.round, r.tasks);
    if (r.tasks == 0)
    {
        OppScheduleNext(tor);
        return;
    }
    for (uint32_t grp : groups)
    {
        const auto& toks = m_groupTokens[grp];
        for (size_t k = 0; k < toks.size(); k++)
            r.pool[r.hosts[(k + grp) % r.hosts.size()]][grp].push_back(toks[k]);
    }
    for (uint32_t host : r.hosts)
        for (uint32_t grp : groups)
            OppDispatch(r, host, grp);
}

void
ActiveMeasurement::OppDispatch(OppRack& r, uint32_t host, uint32_t group)
{
    auto& q = r.queue[host][group];
    auto& pool = r.pool[host][group];
    while (!q.empty() && !pool.empty())
    {
        uint32_t tok = pool.back();
        pool.pop_back();
        OppTask t = q.front();
        q.pop_front();
        OppInject(r, t, tok);
    }
    if (q.empty() && !pool.empty())
    {
        auto it = std::find(r.hosts.begin(), r.hosts.end(), host);
        size_t idx = it - r.hosts.begin();
        for (size_t s = 1; s < r.hosts.size(); s++)
        {
            uint32_t h2 = r.hosts[(idx + s) % r.hosts.size()];
            auto& q2 = r.queue[h2][group];
            if (q2.empty())
                continue;
            auto& p2 = r.pool[h2][group];
            p2.insert(p2.end(), pool.begin(), pool.end());
            pool.clear();
            OppDispatch(r, h2, group);
            break;
        }
    }
}

void
ActiveMeasurement::OppInject(OppRack& r, const OppTask& t, uint32_t token)
{
    uint32_t seq = ++m_tokenSeq[token];
    OppPending pend;
    pend.task = t;
    pend.rack = r.tor;
    pend.token = token;
    pend.sent = Simulator::Now();
    pend.paths = topo->Paths(t.firstHop, t.dstHost);
    pend.nPaths = pend.paths.size();
    m_oppPending[{token, seq}] = pend;
    Simulator::ScheduleWithContext(t.host,
                                   NanoSeconds(0),
                                   &ActiveMeasurement::OppSendProbes,
                                   this,
                                   token,
                                   seq);
}

void
ActiveMeasurement::OppSendProbes(uint32_t token, uint32_t seq)
{
    uint32_t host, nic;
    MeasFlowKey key;
    uint16_t pg;
    bool isPhase2 = false;
    std::vector<std::vector<uint16_t>> paths;
    {
        std::lock_guard<std::mutex> g(m_mutex);
        auto it = m_oppPending.find({token, seq});
        if (it == m_oppPending.end())
            return;
        host = it->second.task.host;
        nic = it->second.task.nic;
        key = it->second.task.key;
        pg = it->second.task.pg;
        isPhase2 = it->second.isPhase2;
        paths = it->second.paths;
    }
    Ptr<RdmaHw> hw = RdmaOf(host);
    uint32_t maxHops = 0;
    for (const auto& path : paths)
    {
        OppTag t;
        t.isPhase2 = isPhase2 ? 1 : 0;
        t.tokenId = token;
        t.tokenSeq = seq;
        t.remHop = static_cast<uint8_t>(path.size() - 1);
        t.prevLink = MeasLink(host, path[0]);
        maxHops = std::max<uint32_t>(maxHops, path.size() - 1);
        Ptr<Packet> p =
            BuildUdpPacket(key.sip, key.dip, key.sport, key.dport, pg, OPP_MARK, path, cfg.oppProbeSize);
        p->AddPacketTag(t);
        hw->SendMeasPacket(p, nic, pg);
    }
    std::lock_guard<std::mutex> g(m_mutex);
    m_oppProbes += paths.size();
    auto it = m_oppPending.find({token, seq});
    if (it == m_oppPending.end())
        return;
    it->second.timer = Simulator::Schedule(NanoSeconds((maxHops + 1) * cfg.oppTExpireNs),
                                           &ActiveMeasurement::OppTaskTimeout,
                                           this,
                                           token,
                                           seq);
}

void
ActiveMeasurement::OppTaskTimeout(uint32_t token, uint32_t seq)
{
    std::lock_guard<std::mutex> g(m_mutex);
    OppTaskDone(token, seq, nullptr);
}

void
ActiveMeasurement::OppTaskDone(uint32_t token, uint32_t seq, const OppTag* ack)
{
    auto it = m_oppPending.find({token, seq});
    if (it == m_oppPending.end())
        return;
    OppPending pend = it->second;
    m_oppPending.erase(it);
    if (ack)
        Simulator::Cancel(pend.timer);
    m_oppTasksDone++;
    OppRack& r = m_racks[pend.rack];
    const OppTask& t = pend.task;
    const uint64_t now = Simulator::Now().GetNanoSeconds();
    m_lastNs = now;

    MeasLink faulty, cong;
    uint32_t faultyNext = MeasLink::NONE;
    uint64_t maxQ = 0;
    uint32_t acked = 0;
    bool loop = false;
    if (ack)
    {
        faulty = ack->faultyLink;
        faultyNext = ack->faultyNext;
        cong = ack->congLink;
        maxQ = ack->maxQDelay;
        acked = ack->acked;
        loop = ack->loop;
    }
    else
    {
        faulty = MeasLink(t.host, t.firstHop);
    }
    const bool congested = ack && maxQ > cfg.oppTQDelayNs;
    std::string status;
    if (pend.isPhase2)
        status = faulty.Valid() ? "LOOP_P2_LOCALIZED" : "LOOP_P2_UNRESOLVED";
    else if (loop)
        status = "LOOP";
    else if (faulty.Valid())
        status = ack ? "LOSS" : "TIMEOUT";
    else if (congested)
        status = "CONGESTION";
    else if (acked < pend.nPaths)
        status = "INCOMPLETE";
    else
        status = "OK";

    fprintf(m_out, "%s,%lu,%lu,%u,%u,%u,%u,%u,%u,%u,%u,%lu,%lu,%s,%s,%s,%d,%s\n",
            pend.isPhase2 ? "OPP_TASK_P2" : "OPP_TASK", now, r.round, NodeIdOfIp(t.key.sip),
            NodeIdOfIp(t.key.dip), t.key.sport, t.key.dport, token, seq, pend.nPaths, acked,
            ack ? now - pend.sent.GetNanoSeconds() : 0, maxQ, LinkStr(cong).c_str(),
            LinkStr(faulty).c_str(),
            faultyNext == MeasLink::NONE ? "-" : std::to_string(faultyNext).c_str(), int(loop),
            status.c_str());

    std::string flow = FlowStr(t.key);
    if (pend.isPhase2)
    {
        for (uint32_t swId : pend.phase2Switches)
        {
            Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(NodeList::GetNode(swId));
            if (sw)
                sw->OppClearLoopAcl(token);
        }
        if (faulty.Valid())
            fprintf(m_rep, "%lu,OPP,MISCONFIGURED_SWITCH,%u,%u,flow=%s phase=2\n", now, faulty.from,
                    faulty.to, flow.c_str());
        else
            fprintf(m_rep, "%lu,OPP,MISCONFIGURED_SWITCH,-,-,flow=%s phase=2 unresolved\n", now,
                    flow.c_str());
    }
    else
    {
        if (faulty.Valid() && !loop)
        {
            r.loss++;
            if (faultyNext == MeasLink::NONE)
                fprintf(m_rep, "%lu,OPP,PACKET_LOSS,%u,%u,flow=%s\n", now, faulty.from, faulty.to,
                        flow.c_str());
            else
                fprintf(m_rep, "%lu,OPP,PACKET_LOSS_LOGICAL_LINK,%u,%u,next=%u flow=%s\n", now,
                        faulty.from, faulty.to, faultyNext, flow.c_str());
        }
        if (congested)
        {
            r.cong++;
            fprintf(m_rep, "%lu,OPP,CONGESTION,%u,%u,flow=%s qdelay_ns=%lu\n", now, cong.from,
                    cong.to, flow.c_str(), maxQ);
        }
        if (loop)
        {
            r.loops++;
            fprintf(m_rep, "%lu,OPP,FORWARDING_LOOP,%s,flow=%s\n", now, LinkStr(faulty).c_str(),
                    flow.c_str());
            // Paper Appendix C Phase 2: routing misconfiguration localization.
            std::set<uint32_t> expectedSwitches;
            std::set<MeasLink> expectedLinks;
            for (const auto& path : pend.paths)
            {
                expectedLinks.insert(MeasLink(t.host, path[0]));
                for (size_t k = 0; k + 1 < path.size(); k++)
                {
                    if (TypeOf(path[k]) == 1)
                        expectedSwitches.insert(path[k]);
                    expectedLinks.insert(MeasLink(path[k], path[k + 1]));
                }
            }
            if (faulty.Valid() && expectedSwitches.count(faulty.from) && !expectedLinks.count(faulty))
            {
                // Unexpected link from an on-path switch: directly attribute misconfiguration.
                fprintf(m_rep, "%lu,OPP,MISCONFIGURED_SWITCH,%u,%u,flow=%s phase=2_direct\n", now,
                        faulty.from, faulty.to, flow.c_str());
            }
            else
            {
                // Authorize only expected on-path switches for this token and re-inject Phase 2.
                for (uint32_t swId : expectedSwitches)
                {
                    Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(NodeList::GetNode(swId));
                    if (sw)
                        sw->OppAddLoopAcl(token);
                }
                uint32_t p2Seq = ++m_tokenSeq[token];
                OppPending p2;
                p2.task = t;
                p2.rack = pend.rack;
                p2.token = token;
                p2.sent = Simulator::Now();
                p2.paths = pend.paths;
                p2.nPaths = pend.nPaths;
                p2.isPhase2 = true;
                p2.phase2Switches = std::move(expectedSwitches);
                m_oppPending[{token, p2Seq}] = std::move(p2);
                Simulator::ScheduleWithContext(t.host,
                                               NanoSeconds(0),
                                               &ActiveMeasurement::OppSendProbes,
                                               this,
                                               token,
                                               p2Seq);
                return; // Defer token release, round end, and MEAS_PERIOD stop until Phase 2 finishes.
            }
        }
        if (!faulty.Valid() && !loop && acked >= pend.nPaths)
            r.ok++;
    }

    r.pool[t.host][t.group].push_back(token);
    if (r.outstanding > 0)
        r.outstanding--;
    OppDispatch(r, t.host, t.group);
    if (r.outstanding == 0)
    {
        fprintf(m_rep, "%lu,OPP,ROUND_END,%u,%lu,tasks=%u ok=%u loss=%u congestion=%u loop=%u duration_ns=%lu\n",
                now, r.tor, r.round, r.tasks, r.ok, r.loss, r.cong, r.loops,
                now - r.start.GetNanoSeconds());
        fflush(m_rep);
        fflush(m_out);
        OppScheduleNext(r.tor);
    }
}

void
ActiveMeasurement::OppScheduleNext(uint32_t tor)
{
    if (Simulator::Now().GetMicroSeconds() + cfg.periodUs > cfg.endUs)
        return;
    const uint64_t now = Simulator::Now().GetNanoSeconds();
    const uint64_t last = m_lastDataNs.load(std::memory_order_seq_cst);
    if (cfg.oppIdleStopUs > 0 && now > last && now - last > cfg.oppIdleStopUs * 1000)
    {
        m_dormantRacks.insert(tor);
        m_dormant.store(true, std::memory_order_seq_cst);
        const uint64_t last2 = m_lastDataNs.load(std::memory_order_seq_cst);
        if (last2 == last || (now > last2 && now - last2 > cfg.oppIdleStopUs * 1000))
            return;
        m_dormantRacks.erase(tor);
        if (m_dormantRacks.empty())
            m_dormant.store(false, std::memory_order_seq_cst);
    }
    Simulator::ScheduleWithContext(tor,
                                   MicroSeconds(cfg.periodUs),
                                   &ActiveMeasurement::OppStartRound,
                                   this,
                                   tor);
}

void
ActiveMeasurement::WakeDormantRacks()
{
    std::lock_guard<std::mutex> g(m_mutex);
    if (!m_dormant.load(std::memory_order_seq_cst))
        return;
    for (uint32_t tor : m_dormantRacks)
        if (Simulator::Now().GetMicroSeconds() + cfg.periodUs <= cfg.endUs)
            Simulator::ScheduleWithContext(tor,
                                           MicroSeconds(cfg.periodUs),
                                           &ActiveMeasurement::OppStartRound,
                                           this,
                                           tor);
    m_dormantRacks.clear();
    m_dormant.store(false, std::memory_order_seq_cst);
}

}
