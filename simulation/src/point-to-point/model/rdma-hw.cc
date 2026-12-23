#include "rdma-hw.h"

#include "active-measurement.h"

#include "cn-header.h"
#include "ppp-header.h"
#include "qbb-header.h"

#include "ns3/boolean.h"
#include "ns3/data-rate.h"
#include "ns3/double.h"
#include "ns3/pointer.h"
#include "ns3/ppp-header.h"
#include "ns3/sr-header.h"
#include "ns3/uinteger.h"
#include <ns3/ipv4-header.h>
#include <ns3/node-list.h>
#include <ns3/telemetry-header.h>
#include <ns3/simple-seq-ts-header.h>
#include <ns3/simulator.h>
#include <ns3/udp-header.h>
#ifdef NS3_MTP
#include "ns3/mtp-interface.h"
#endif
#include <iostream> // debug

namespace ns3
{
NS_LOG_COMPONENT_DEFINE("RdmaHw");
NS_OBJECT_ENSURE_REGISTERED(RdmaHw);

// Same one-liner as astra-sim's common.h::ip_to_node_id. Duplicated rather
// than shared because RdmaHw lives in the ns-3 core library, which cannot
// depend on the astra-sim ns3 frontend that links against it; this needs
// no shared state, just the IP address's own bit layout.
static uint32_t
IpToNodeId(uint32_t ip)
{
    return (ip >> 8) & 0xffff;
}

TypeId
RdmaHw::GetTypeId(void)
{
    static TypeId tid =
        TypeId("ns3::RdmaHw")
            .SetParent<Object>()
            .AddAttribute("MinRate",
                          "Minimum rate of a throttled flow",
                          DataRateValue(DataRate("100Mb/s")),
                          MakeDataRateAccessor(&RdmaHw::m_minRate),
                          MakeDataRateChecker())
            .AddAttribute("Mtu",
                          "Mtu.",
                          UintegerValue(1000),
                          MakeUintegerAccessor(&RdmaHw::m_mtu),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("CcMode",
                          "which mode of DCQCN is running",
                          UintegerValue(0),
                          MakeUintegerAccessor(&RdmaHw::m_cc_mode),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("NACKGenerationInterval",
                          "The NACK Generation interval",
                          DoubleValue(500.0),
                          MakeDoubleAccessor(&RdmaHw::m_nack_interval),
                          MakeDoubleChecker<double>())
            .AddAttribute("L2ChunkSize",
                          "Layer 2 chunk size. Disable chunk mode if equals to 0.",
                          UintegerValue(0),
                          MakeUintegerAccessor(&RdmaHw::m_chunk),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("L2AckInterval",
                          "Layer 2 Ack intervals. Disable ack if equals to 0.",
                          UintegerValue(0),
                          MakeUintegerAccessor(&RdmaHw::m_ack_interval),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("RateAI",
                          "Rate increment unit in AI period",
                          DataRateValue(DataRate("5Mb/s")),
                          MakeDataRateAccessor(&RdmaHw::m_rai),
                          MakeDataRateChecker())
            .AddAttribute("RateHAI",
                          "Rate increment unit in hyperactive AI period",
                          DataRateValue(DataRate("50Mb/s")),
                          MakeDataRateAccessor(&RdmaHw::m_rhai),
                          MakeDataRateChecker())
            .AddAttribute("VarWin",
                          "Use variable window size or not",
                          BooleanValue(false),
                          MakeBooleanAccessor(&RdmaHw::m_var_win),
                          MakeBooleanChecker())
            .AddAttribute("RateBound",
                          "Bound packet sending by rate, for test only",
                          BooleanValue(true),
                          MakeBooleanAccessor(&RdmaHw::m_rateBound),
                          MakeBooleanChecker())
            .AddAttribute("GPUsPerServer",
                          "the number of gpus in a server, used for routing",
                          UintegerValue(1),
                          MakeUintegerAccessor(&RdmaHw::m_gpus_per_server),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("TotalPauseTimes",
                          "The number of pause times to simulate PFC pause due to PCIe",
                          UintegerValue(0),
                          MakeUintegerAccessor(&RdmaHw::m_total_pause_times),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("NVLS_enable",
                          "NVLS enable info",
                          UintegerValue(0),
                          MakeUintegerAccessor(&RdmaHw::nvls_enable),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("NicCoalesceMethod",
                          "The Nic's coalesce method",
                          EnumValue(NicCoalesceMethod::PER_QP),
                          MakeEnumAccessor(&RdmaHw::m_nic_coalesce_method),
                          MakeEnumChecker(NicCoalesceMethod::PER_QP,
                                          "PER_QP",
                                          NicCoalesceMethod::PER_IP,
                                          "PER_IP"))
            .AddAttribute("CnpInterval",
                          "The Cnp interval",
                          TimeValue(MicroSeconds(4)),
                          MakeTimeAccessor(&RdmaHw::m_cnp_interval),
                          MakeTimeChecker())
            .AddAttribute("EnableRto",
                          "Enable Rto timer (experimental)",
                          BooleanValue(false),
                          MakeBooleanAccessor(&RdmaHw::m_enable_rto),
                          MakeBooleanChecker())
            .AddAttribute("RetransmissionMode",
                          "How lost packets are repaired: GO_BACK_N, GO_BACK_ZERO or SELECTIVE_REPEAT",
                          EnumValue(GO_BACK_N),
                          MakeEnumAccessor(&RdmaHw::m_retxMode),
                          MakeEnumChecker(GO_BACK_N,
                                          "GO_BACK_N",
                                          GO_BACK_ZERO,
                                          "GO_BACK_ZERO",
                                          SELECTIVE_REPEAT,
                                          "SELECTIVE_REPEAT"))
            .AddAttribute("SourceRouting",
                          "Tag outgoing data/ACK/NACK packets with a Source Routing "
                          "Header built by the SourceRouteCallback, instead of "
                          "relying on switch-side ECMP",
                          BooleanValue(false),
                          MakeBooleanAccessor(&RdmaHw::m_sourceRouting),
                          MakeBooleanChecker())
            .AddAttribute("TelemetryFlowIndex",
                          "Stamp every source-routed packet with a telemetry header "
                          "carrying, for each hop of its path, the index this flow holds "
                          "at that hop's switch (see TELEMETRY_FLOW_INDEX_PLAN.md)",
                          BooleanValue(false),
                          MakeBooleanAccessor(&RdmaHw::m_telemetryFlowIndex),
                          MakeBooleanChecker())
            .AddAttribute("TelemetryOnAcks",
                          "Also stamp ACK/NACK packets. They are ~60 bytes, so the "
                          "telemetry header is proportionally much heavier on them",
                          BooleanValue(true),
                          MakeBooleanAccessor(&RdmaHw::m_telemetryOnAcks),
                          MakeBooleanChecker())
            .AddAttribute("ExpectedFlowHitTracking",
                          "Record, for every source-routed packet this host sends, "
                          "which real switches (NVSwitches excluded) it is expected "
                          "to traverse, keyed by the packet's 5-tuple -- an oracle "
                          "dumped per host at the end of the run for later comparison "
                          "against actual switch-side counters",
                          BooleanValue(false),
                          MakeBooleanAccessor(&RdmaHw::m_expectedFlowHitTracking),
                          MakeBooleanChecker());
    return tid;
}

RdmaHw::RdmaHw()
{
}

void
RdmaHw::enable_nvls()
{
    nvls_enable = 1;
}

void
RdmaHw::disable_nvls()
{
    nvls_enable = 0;
}

void
RdmaHw::add_nvswitch(uint32_t nvswitch_id)
{
    nvswitch_set.insert(nvswitch_id);
}

void
RdmaHw::SetNode(Ptr<Node> node)
{
    m_node = node;
}

void
RdmaHw::Setup(QpCompleteCallback cb,
              SendCompleteCallback send_cb,
              RecvCompleteCallback recv_cb,
              MessageCompleteCallback message_cb)
{
    tx_bytes.resize(m_nic.size());
    last_tx_bytes.resize(m_nic.size());
    m_nic_peripTable.resize(m_nic.size());
    for (uint32_t i = 0; i < m_nic.size(); i++)
    {
        tx_bytes[i] = 0;
        last_tx_bytes[i] = 0;
        Ptr<QbbNetDevice> dev = m_nic[i].dev;
        if (dev == NULL)
        {
            continue;
        }
        // share data with NIC
        dev->m_rdmaEQ->m_qpGrp = m_nic[i].qpGrp;
        // setup callback
        dev->m_rdmaReceiveCb = MakeCallback(&RdmaHw::Receive, this);
        dev->m_rdmaSentCb = MakeCallback(&RdmaHw::SendPacketComplete, this);
        dev->m_rdmaLinkDownCb = MakeCallback(&RdmaHw::SetLinkDown, this);
        dev->m_rdmaPktSent = MakeCallback(&RdmaHw::PktSent, this);
        dev->m_rdmaUpdateTxBytes = MakeCallback(&RdmaHw::UpdateTxBytes, this);
        // config NIC
        dev->m_rdmaEQ->m_rdmaGetNxtPkt = MakeCallback(&RdmaHw::GetNxtPacket, this);
    }
    // setup qp complete callback
    m_qpCompleteCallback = cb;
    m_sendCompleteCallback = send_cb;
    m_recvCompleteCallback = recv_cb;
    m_messageCompleteCallback = message_cb;
}

uint32_t
ip_to_node_id(Ipv4Address ip)
{
    return (ip.Get() >> 8) & 0xffff;
}

uint32_t
RdmaHw::GetNicIdxOfQp(Ptr<RdmaQueuePair> qp)
{
    uint32_t src = qp->m_src;
    uint32_t dst = qp->m_dest;
    if (src / m_gpus_per_server == dst / m_gpus_per_server ||
        m_rtTable_nxthop_nvswitch.count(qp->dip.Get()) != 0)
    { // src and dst are in the same server, communicate through nvswitch
        auto& v = m_rtTable_nxthop_nvswitch[qp->dip.Get()];
        if (v.empty())
        {
            throw std::runtime_error("No path found from node " + std::to_string(src) +
                                     " to node " + std::to_string(dst));
        }
        return v[qp->GetHash() % v.size()];
    }
    else
    { // src and dst don't in the same server, communicate through swicth
        auto& v = m_rtTable[qp->dip.Get()];
        if (v.empty())
        {
            throw std::runtime_error("No path found from node " + std::to_string(src) +
                                     " to node " + std::to_string(dst));
        }
        return v[qp->GetHash() % v.size()];
    }
}

uint64_t
RdmaHw::GetQpKey(uint32_t dip, uint16_t sport, uint16_t pg)
{
    return ((uint64_t)dip << 32) | ((uint64_t)sport << 16) | (uint64_t)pg;
}

Ptr<RdmaQueuePair>
RdmaHw::GetQp(uint32_t dip, uint16_t sport, uint16_t pg)
{
    uint64_t key = GetQpKey(dip, sport, pg);
    auto it = m_qpMap.find(key);
    if (it != m_qpMap.end())
    {
        return it->second;
    }
    return NULL;
}

Ptr<RdmaQueuePair>
RdmaHw::AddQueuePair(uint32_t src,
                     uint32_t dest,
                     uint64_t size,
                     uint16_t pg,
                     Ipv4Address sip,
                     Ipv4Address dip,
                     uint16_t sport,
                     uint16_t dport,
                     uint32_t win,
                     uint64_t baseRtt,
                     Callback<void> notifyAppFinish,
                     Callback<void> notifyAppSent)
{
    // create qp
    Ptr<RdmaQueuePair> qp = CreateObject<RdmaQueuePair>(pg, sip, dip, sport, dport);
    qp->SetSrc(src);
    qp->SetDest(dest);
    // Resolve this flow's per-switch telemetry indices once, here, rather than
    // per packet: the 5-tuple is fixed for the QP's whole life and only the
    // path varies. Data packets are always 0x11.
    if (m_telemetryFlowIndex && !m_telemetryIndexCb.IsNull())
        qp->m_telIdx = m_telemetryIndexCb(sip.Get(), dip.Get(), sport, dport, 0x11);
    qp->SetWin(win);
    qp->SetBaseRtt(baseRtt);
    qp->SetVarWin(m_var_win);
    qp->SetAppNotifyCallback(notifyAppFinish);
    qp->SetAppSentCallback(notifyAppSent);

    if (size != 0) {
        qp->PushMessage(size, 0, 0, notifyAppFinish, notifyAppSent);
    }

    // add qp
    uint32_t nic_idx = GetNicIdxOfQp(qp);

    // Assign the qp to specific qbbnetdevice
    m_nic[nic_idx].qpGrp->AddQp(qp);
    uint64_t key = GetQpKey(dip.Get(), sport, pg);
    m_qpMap[key] = qp;
    qp_cnp[key] = 0;
    last_qp_cnp[key] = 0;
    last_qp_rate[key] = 0;

    // set init variables
    DataRate m_bps = m_nic[nic_idx].dev->GetDataRate();
    qp->m_rate = m_bps;
    qp->m_max_rate = m_bps;


    // Sized only, never transmitted -- must not count toward the expected-hit oracle.
    Ptr<Packet> mtuPacket = GenDataPacket(qp, m_mtu, false);
    qp->m_tokenBucket.Init(
        mtuPacket->GetSize(),
        Simulator::Now(),
        std::max(mtuPacket->GetSize(), m_nic[nic_idx].dev->m_rdmaEQ->m_token_per_round) * 2);

    QpStartCC(qp);

    // NVLS settings
    if (nvls_enable == 1)
    {
        qp->nvls_enable = 1;
    }
    else
    {
        qp->nvls_enable = 0;
    }
    // Notify Nic
    m_nic[nic_idx].dev->NewQp(qp);

    return qp;
}

void
RdmaHw::DeleteQueuePair(Ptr<RdmaQueuePair> qp)
{
    // remove qp from the m_qpMap
    uint64_t key = GetQpKey(qp->dip.Get(), qp->sport, qp->m_pg);
    m_qpMap.erase(key);
    qp_cnp.erase(key);
    last_qp_cnp.erase(key);
    last_qp_rate.erase(key);
}

void
RdmaHw::QpStartCC(Ptr<RdmaQueuePair> qp)
{
    TypeId congTypeId;
    switch (m_cc_mode) {
    case 1:
        congTypeId = MellanoxDcqcn::GetTypeId();
        break;
    case 3:
        congTypeId = Hpcc::GetTypeId();
        break;
    case 7:
        congTypeId = Timely::GetTypeId();
        break;
    case 8:
        congTypeId = Dctcp::GetTypeId();
        break;
    case 10:
        congTypeId = HpccPint::GetTypeId();
        break;
    case 11:
        congTypeId = Swift::GetTypeId();
        break;
    case 12:
        congTypeId = RealDcqcn::GetTypeId();
        break;
    case 13:
        congTypeId = HpccEcn::GetTypeId();
        break;
    default:
        NS_FATAL_ERROR(
            "cc_mode" << m_cc_mode << " can not match any CongestionTypeId");
        break;
    }

    uint32_t nic_idx = GetNicIdxOfQp(qp);

    bool createAlgo = false;
    if (m_nic_coalesce_method == NicCoalesceMethod::PER_QP) {
        ObjectFactory congestionAlgorithmFactory;
        congestionAlgorithmFactory.SetTypeId(congTypeId);
        Ptr<RdmaCongestionOps> algo = congestionAlgorithmFactory.Create<RdmaCongestionOps>();
        qp->m_congestionControl = algo;
        createAlgo = true;
    } else if (m_nic_coalesce_method == NicCoalesceMethod::PER_IP) {
        auto& mp = m_nic_peripTable[nic_idx];
        if (mp.find(qp->dip.Get()) == mp.end()) {
            // Create new tableEntry
            mp[qp->dip.Get()] = CreateObject<NicPerIpTableEntry>();

            ObjectFactory congestionAlgorithmFactory;
            congestionAlgorithmFactory.SetTypeId(congTypeId);
            Ptr<RdmaCongestionOps> algo =
                congestionAlgorithmFactory.Create<RdmaCongestionOps>();
            mp[qp->dip.Get()]->m_congestionControl = algo;
            createAlgo = true;
        }
        qp->m_congestionControl = mp[qp->dip.Get()]->m_congestionControl;
        mp[qp->dip.Get()]->qpNum++;
    }

    if (createAlgo) {
        qp->m_congestionControl->SetHw(this, m_nic[nic_idx].dev);
        qp->m_congestionControl->LazyInit(qp, qp->m_rate);
        if(!m_cc_configs.empty()){
            for(auto& cc_config : m_cc_configs){
                qp->m_congestionControl->SetAttribute(cc_config.first, *(cc_config.second));
            }
            m_cc_configs.clear();
        }
    }
}

void
RdmaHw::QpStopCC(Ptr<RdmaQueuePair> qp)
{
    uint32_t nic_idx = GetNicIdxOfQp(qp);

    qp->m_congestionControl->QpComplete(qp);
    if (m_nic_coalesce_method == NicCoalesceMethod::PER_QP)
    {
        qp->m_congestionControl->AllComplete();
    }
    else if (m_nic_coalesce_method == NicCoalesceMethod::PER_IP)
    {
        m_nic_peripTable[nic_idx][qp->dip.Get()]->qpNum--;
        if(m_nic_peripTable[nic_idx][qp->dip.Get()]->qpNum == 0)
        {
            // No qp exists
            // std::cout<<"No qp exists, so delete the ip "<<qp->dip.Get()<<" from nic "<<nic_idx<<std::endl;
            m_nic_peripTable[nic_idx][qp->dip.Get()]->m_congestionControl->AllComplete();
            m_nic_peripTable[nic_idx].erase(qp->dip.Get());
        }
    }
}

Ptr<RdmaRxQueuePair>
RdmaHw::GetRxQp(uint32_t sip,
                uint32_t dip,
                uint16_t sport,
                uint16_t dport,
                uint16_t pg,
                bool create)
{
    uint64_t key = ((uint64_t)dip << 32) | ((uint64_t)pg << 16) | (uint64_t)dport;
#ifdef NS3_MTP
    MtpInterface::CriticalSection cs;
#endif
    auto it = m_rxQpMap.find(key);
    if (it != m_rxQpMap.end())
    {
        return it->second;
    }
    if (create)
    {
        // create new rx qp
        Ptr<RdmaRxQueuePair> q = CreateObject<RdmaRxQueuePair>();
        // init the qp
        q->sip = sip;
        q->dip = dip;
        q->sport = sport;
        q->dport = dport;
        q->m_ecn_source.qIndex = pg;
        // store in map
        m_rxQpMap[key] = q;
        return q;
    }
    return NULL;
}

uint32_t
RdmaHw::GetNicIdxOfRxQp(Ptr<RdmaRxQueuePair> q)
{
    // BUG就出现在这里了，首先要判断m_rtTable[q->dip]是否存在，若不存在就去判断m_rtTable_nxthop_nvswitch是否存在，如果都不存在，那么就输出错误
    // auto &v = m_rtTable[q->dip];

    if (m_rtTable.count(q->dip) != 0)
    {
        auto& v = m_rtTable[q->dip];
        if (v.size() > 0)
        {
            return v[q->GetHash() % v.size()];
        }
        else
        {
            NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
        }
    }
    else if (m_rtTable_nxthop_nvswitch.count(q->dip) != 0)
    {
        auto& v = m_rtTable_nxthop_nvswitch[q->dip];
        if (v.size() > 0)
        {
            return v[q->GetHash() % v.size()];
        }
        else
        {
            NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
        }
    }
    else
    {
        NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
    }
    NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
}

void
RdmaHw::DeleteRxQp(uint32_t dip, uint16_t pg, uint16_t dport)
{
    uint64_t key = ((uint64_t)dip << 32) | ((uint64_t)pg << 16) | (uint64_t)dport;
    m_rxQpMap.erase(key);
}

int
RdmaHw::SendPacketComplete(Ptr<Packet> p, CustomHeader& ch)
{
    if (ch.udp.seq & ActiveMeasurement::OPP_MARK)
    {
        return 0;
    }
    uint16_t qIndex = ch.udp.pg;
    uint16_t port = ch.udp.sport;
    // uint8_t cnp = (ch.flags >> qbbHeader::FLAG_CNP) & 1;
    // int i;
    Ptr<RdmaQueuePair> qp = GetQp(ch.dip, port, qIndex);
    if (qp == NULL)
    {
        return 0;
    }
    if (qp->GetBytesLeft() <= 0)
    {
        SendComplete(qp);
    }
    return 0;
}

void
RdmaHw::SendComplete(Ptr<RdmaQueuePair> qp)
{
    NS_ASSERT(!m_sendCompleteCallback.IsNull());
    if (qp->m_messages.empty())
    {
        return;
    }
    RdmaQueuePair::RdmaMessage& msg = qp->m_messages.front();
    if (!msg.m_sent)
    {
        msg.m_sent = true;
        m_sendCompleteCallback(qp, msg);
    }
}

int
RdmaHw::ReceiveUdp(Ptr<Packet> p, CustomHeader& ch)
{
    uint8_t ecnbits = ch.GetIpv4EcnBits();

    uint32_t payload_size = p->GetSize() - ch.GetSerializedSize();
    Ptr<RdmaRxQueuePair> rxQp =
        GetRxQp(ch.dip, ch.sip, ch.udp.dport, ch.udp.sport, ch.udp.pg, false);
    NS_ASSERT(rxQp);
    if (ecnbits != 0)
    {
        rxQp->m_ecn_source.ecnbits |= ecnbits;
        rxQp->m_ecn_source.qfb++;
    }
    rxQp->m_ecn_source.total++;
    rxQp->m_milestone_rx = m_ack_interval;

    const RxAction x = ReceiverCheckSeq(ch.udp.seq, rxQp, payload_size, false);
    if (x == RX_ACK || x == RX_NACK || x == RX_DUPLICATE || x == RX_SACK)
    {
        qbbHeader seqh;
        seqh.SetSeq(rxQp->ReceiverNextExpectedSeq);
        seqh.SetPG(ch.udp.pg);
        seqh.SetSport(ch.udp.dport);
        seqh.SetDport(ch.udp.sport);
        seqh.SetIntHeader(ch.udp.ih);
        if (ecnbits)
        {
            if (m_cc_mode == 1)
            {
                seqh.SetCnp();
            }
            else
            {
                uint64_t key = 0;
                if (m_nic_coalesce_method == NicCoalesceMethod::PER_IP)
                {
                    key = GetNicIdxOfRxQp(rxQp); // each nic has a timer
                }
                else if (m_nic_coalesce_method == NicCoalesceMethod::PER_QP)
                {
                    key = GetQpKey(ch.sip, ch.udp.sport, ch.udp.pg); // each rxqp has a timer
                }
                if (m_cnpTable.count(key) == 0)
                {
                    // Create new tableEntry
                    m_cnpTable[key] = Simulator::Now() - m_cnp_interval;
                }
                if (Simulator::Now() - m_cnpTable[key] >= m_cnp_interval)
                {
                    seqh.SetCnp();
                    m_cnpTable[key] = Simulator::Now();
                }
            }
        }

        // a SACK adds a 4 B PSN field, filling the 60 B minimum-frame padding first
        const int sackBytes = (x == RX_SACK) ? 4 : 0;
        Ptr<Packet> newp = Create<Packet>(
            std::max(60 - 14 - 20 - (int)seqh.GetSerializedSize() - sackBytes, 0) + sackBytes);
        newp->AddHeader(seqh);
        if (x == RX_SACK)
        {
            RdmaSackTag sack;
            sack.psn = ch.udp.seq;
            newp->AddPacketTag(sack);
        }

        uint8_t l4Proto = (x == RX_NACK ? 0xFD : 0xFC); // nack=0xFD, ack=0xFC (also the re-ACK of a duplicate)
        if (m_sourceRouting && !m_sourceRouteCb.IsNull())
        {
            // Reverse direction: this node (ch.dip) -> original sender (ch.sip).
            // A fresh call per ACK/NACK, independent of the data packet it is
            // acknowledging, so it may take a different equal-cost path.
            std::vector<uint16_t> path =
                m_sourceRouteCb(IpToNodeId(ch.dip), IpToNodeId(ch.sip),
                                GetPeerNodeIdOfNic(GetNicIdxOfRxQp(rxQp)),
                                (uint64_t(l4Proto) << 32) | (uint64_t(ch.udp.dport) << 16) | ch.udp.sport,
                                false);
            if (!path.empty())
            {
                // sip/dip/sport/dport reversed relative to the original data
                // packet's ch fields, to match this ACK/NACK packet's own
                // actual wire-level 5-tuple (it really is sent from ch.dip to
                // ch.sip) -- see RecordExpectedFlowHits/FLOW_HIT_ORACLE_PLAN.md.
                if (m_expectedFlowHitTracking)
                {
                    RecordExpectedFlowHits(path,
                                            ch.dip,
                                            ch.sip,
                                            ch.udp.dport,
                                            ch.udp.sport,
                                            l4Proto);
                }
                // The segment list now carries the FULL path, first hop included, so every
                // switch can identify itself as segs[ptr-1]. ptr therefore starts at 1:
                // at 0 the first switch would read its own id, which is not in its
                // neighbour table, and drop the packet.
                std::vector<uint16_t> segs(path.begin(), path.end());
                if (segs.size() >= 2)
                {
                    uint8_t inner = l4Proto;
                    if (m_telemetryFlowIndex && m_telemetryOnAcks)
                    {
                        // Resolve once per rxQp, using the same reversed tuple
                        // the oracle call above uses. NACK (0xFD) folds onto
                        // ACK (0xFC) for indexing -- they are the same logical
                        // reverse-direction flow and a flow list built from
                        // fct.txt contains no NACK rows at all -- so one cached
                        // pointer serves both.
                        if (!rxQp->m_telIdxResolved)
                        {
                            if (!m_telemetryIndexCb.IsNull())
                                rxQp->m_telIdx = m_telemetryIndexCb(ch.dip,
                                                                    ch.sip,
                                                                    ch.udp.dport,
                                                                    ch.udp.sport,
                                                                    0xFC);
                            rxQp->m_telIdxResolved = true;
                        }
                        TelemetryHeader tel;
                        if (BuildTelemetryHeader(path, rxQp->m_telIdx, inner, tel))
                        {
                            newp->AddHeader(tel);
                            inner = TelemetryHeader::PROTO_NUMBER;
                            m_telemetryStamped++;
                        }
                        else
                        {
                            m_telemetryUnstamped++;
                            if (!rxQp->m_telIdx)
                                m_telemetryMisses[FlowKey5Tuple{ch.dip,
                                                                ch.sip,
                                                                ch.udp.dport,
                                                                ch.udp.sport,
                                                                0xFC}]++;
                        }
                    }
                    SrHeader srh;
                    srh.SetNextHeader(inner);
                    srh.SetPtr(1);
                    srh.SetSegments(segs);
                    newp->AddHeader(srh);
                    l4Proto = SrHeader::PROTO_NUMBER;
                }
            }
        }

        Ipv4Header head; // Prepare IPv4 header
        head.SetDestination(Ipv4Address(ch.sip));
        head.SetSource(Ipv4Address(ch.dip));
        head.SetProtocol(l4Proto);
        head.SetTtl(64);
        head.SetPayloadSize(newp->GetSize());
        head.SetIdentification(rxQp->m_ipid++);
        // GPU receives the packet and generate ACK with NVLS tag
        if (ch.m_tos == 4)
        {
            head.SetTos(4);
        }

        newp->AddHeader(head);
        AddHeader(newp, 0x800); // Attach PPP header
        uint32_t sip = ch.sip;
        uint32_t sid = (sip >> 8) & 0xffff;
        uint32_t dip = ch.dip;
        uint32_t did = (dip >> 8) & 0xffff;
        // send
        uint32_t nic_idx = GetNicIdxOfRxQp(rxQp);
        m_nic[nic_idx].dev->RdmaEnqueueHighPrioQ(newp);
        // 发送给目标 NVSwitch 的报文
        if (did == m_node->GetId() && m_node->GetNodeType() == 2 && ch.m_tos == 4)
        {
            m_nic[nic_idx].dev->SwitchAsHostSend();
        }
        else
        {
            m_nic[nic_idx].dev->TriggerTransmit();
        }
    }
    if (x == RX_ACK)
    {
        NS_ASSERT(!rxQp->m_messages.empty());
        RdmaRxQueuePair::RdmaMessage msg = rxQp->m_messages.front();
        if (rxQp->ReceiverNextExpectedSeq == msg.m_startSeq + msg.m_size)
        {
            //std::cout << " - it is the last packet" << std::endl;
            RecvComplete(rxQp);
        }
    }
    return 0;
}

int
RdmaHw::ReceiveCnp(Ptr<Packet> p, CustomHeader& ch)
{
    // QCN on NIC
    // This is a Congestion signal
    // Then, extract data from the congestion packet.
    // We assume, without verify, the packet is destinated to me
    uint32_t qIndex = ch.cnp.qIndex;
    if (qIndex == 1)
    { // DCTCP
        return 0;
    }
    uint16_t udpport = ch.cnp.fid; // corresponds to the sport
    uint8_t ecnbits = ch.cnp.ecnBits;
    uint16_t qfb = ch.cnp.qfb;
    uint16_t total = ch.cnp.total;

    uint32_t i;
    // get qp
    Ptr<RdmaQueuePair> qp = GetQp(ch.sip, udpport, qIndex);
    if (qp == NULL)
    {
        std::cout << "ERROR: QCN NIC cannot find the flow\n";
    }
    // get nic
    uint32_t nic_idx = GetNicIdxOfQp(qp);
    Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;

    if (qp->m_rate == 0) // lazy initialization
    {
        qp->m_congestionControl->LazyInit(qp, dev->GetDataRate());
    }
    return 0;
}

int
RdmaHw::ReceiveAck(Ptr<Packet> p, CustomHeader& ch)
{
    uint16_t qIndex = ch.ack.pg;
    uint16_t port = ch.ack.dport;
    uint64_t seq = ch.ack.seq;
    uint8_t cnp = (ch.ack.flags >> qbbHeader::FLAG_CNP) & 1;

    Ptr<RdmaQueuePair> qp = GetQp(ch.sip, port, qIndex);
    if (qp == NULL)
    {
        return 0;
    }

    uint32_t nic_idx = GetNicIdxOfQp(qp);
    Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;
    if (m_ack_interval == 0)
    {
        std::cout << "ERROR: shouldn't receive ack\n";
    }
    else
    {
        if (m_retxMode == SELECTIVE_REPEAT)
        {
            const bool progress = qp->Acknowledge(seq);
            RdmaSackTag sack;
            if (p->PeekPacketTag(sack))
                qp->Sack(sack.psn);
            if (progress)
                InitRto(qp);
        }
        else if (m_retxMode == GO_BACK_N)
        {
            if (qp->Acknowledge(seq))
            {
                InitRto(qp);
            }
        }
        else
        {
            uint64_t goback_seq = seq / m_chunk * m_chunk;
            // the ACK of a message's last packet is not rounded down
            if (!qp->m_messages.empty() &&
                seq >= qp->m_messages.front().m_startSeq + qp->m_messages.front().m_size)
                goback_seq = seq;
            if (qp->Acknowledge(goback_seq))
            {
                InitRto(qp);
            }
        }
        if (qp->IsCurMessageFinished())
        {
            QpCompleteMessage(qp);
            // if (qp->IsFinished())
            // {
            //     QpComplete(qp);
            // }
            return 0;
        }
    }
    if (ch.l3Prot == 0xFD) // NACK
    {
        //printf("SEND received NACK for flow %lu (win %u, q->m->len %lu, snd_una %lu, snd_nxt %lu) at %lu\n", qp->m_messages.front().m_flow_id, qp->m_win, qp->m_messages.size(), qp->snd_una, qp->snd_nxt, Simulator::Now().GetTimeStep());
        if (m_retxMode == SELECTIVE_REPEAT)
            qp->QueueRetx(seq);
        else
            RecoverQueue(qp);
    }

    // handle cnp
    if (cnp)
    {
        uint64_t key = GetQpKey(qp->dip.Get(), qp->sport, qp->m_pg);
        qp_cnp[key]++; // update for the number of cnp this qp has received
    }

    qp->m_congestionControl->HandleAck(qp, p, ch);

    uint32_t dip = ch.dip;
    uint32_t did = (dip >> 8) & 0xffff;
    // ACK may advance the on-the-fly window, allowing more packets to send
    if (did == m_node->GetId() && m_node->GetNodeType() == 2)
    {
        m_nic[nic_idx].dev->SwitchAsHostSend();
    }
    else
    {
        m_nic[nic_idx].dev->TriggerTransmit();
    }
    // std:://cout << "ack triggere transmitted\n";
    return 0;
}

int
RdmaHw::Receive(Ptr<Packet> p, CustomHeader& ch)
{
    if (ActiveMeasurement::Get().cfg.type != MeasType::NONE &&
        ActiveMeasurement::Get().HostReceive(this, p, ch))
    {
        return 0;
    }
    if (ch.l3Prot == 0x11)
    { // UDP
        ReceiveUdp(p, ch);
    }
    else if (ch.l3Prot == 0xFF)
    { // CNP
        ReceiveCnp(p, ch);
    }
    else if (ch.l3Prot == 0xFD)
    { // NACK
        ReceiveAck(p, ch);
    }
    else if (ch.l3Prot == 0xFC)
    { // ACK
        ReceiveAck(p, ch);
    }
    return 0;
}

RdmaHw::RxAction
RdmaHw::ReceiverCheckSeq(uint64_t seq, Ptr<RdmaRxQueuePair> q, uint32_t size, bool ooo_recursion)
{
    uint64_t expected = q->ReceiverNextExpectedSeq;
    if (seq == expected)
    {
        q->ReceiverNextExpectedSeq = expected + size;

        // handle any previously received out of sequence packets
        bool ooo_ack = false;
        while (!q->m_outOfSeqPackets.empty())
        {
            const auto nxt = q->m_outOfSeqPackets.begin();
            uint64_t ooo_seq  = nxt->first;
            uint32_t ooo_size = nxt->second;
            q->m_outOfSeqPackets.erase(nxt);
            if (const RxAction ret = ReceiverCheckSeq(ooo_seq, q, ooo_size, true);
                ret != RX_ACK && ret != RX_IN_ORDER)
            {
                q->m_outOfSeqPackets[ooo_seq] = ooo_size;
                break;
            }
            else if (ret == RX_ACK)
            {
                ooo_ack = true;
            }
        }

        if (q->ReceiverNextExpectedSeq >= q->m_milestone_rx)
        {
            q->m_milestone_rx += m_ack_interval;
            return RX_ACK;
        }
        else if (ooo_ack || q->ReceiverNextExpectedSeq % m_chunk == 0)
        {
            return RX_ACK;
        }
        else
        {
            return RX_IN_ORDER;
        }
    }
    else if (ooo_recursion)
    {
        return RX_OOO_STORED;
    }
    else if (seq > expected)
    {
        // Store out-of-sequence packets up to a certain bound: the sender's
        // window (one BDP with HAS_WIN 1), unbounded when the QP has no window
        // (HAS_WIN 0), like the sender.
        // FIXME m_win might be variable, find a better way to cap m_outOfSeqPackets
        if (q->m_ooo && (q->m_win == 0 || q->m_outOfSeqPackets.size() < q->m_win / m_mtu + 2))
        {
            if (q->m_outOfSeqPackets.find(seq) == q->m_outOfSeqPackets.end())
            {
                q->m_outOfSeqPackets[seq] = size;
                return m_retxMode == SELECTIVE_REPEAT ? RX_SACK : RX_OOO_STORED;
            }
            else
            {
                return m_retxMode == SELECTIVE_REPEAT ? RX_SACK : RX_OOO_DUPLICATE;
            }
        }
        //printf("RECV out of order and window for flow %lu (win %u, ooo.size %lu, ooo min %u, ooo max %u, q->m->len %lu, seq %lu, expected %lu) at %lu\n", q->m_messages.front().m_flow_id, q->m_win, q->m_outOfSeqPackets.size(), q->m_outOfSeqPackets.begin()->first, q->m_outOfSeqPackets.rbegin()->first, q->m_messages.size(), seq, expected, Simulator::Now().GetTimeStep());
        // Generate NACK
        if (Simulator::Now() >= q->m_nackTimer || q->m_lastNACK != expected)
        {
            //printf("NACK %lu\n", q->m_messages.front().m_flow_id);
            q->m_nackTimer = Simulator::Now() + NanoSeconds(m_nack_interval*1000);
            q->m_lastNACK = expected;
            if (m_retxMode == GO_BACK_ZERO)
            {
                q->ReceiverNextExpectedSeq = q->ReceiverNextExpectedSeq / m_chunk * m_chunk;
            }
            return RX_NACK;
        }
        else
        {
            return RX_NO_REPLY;
        }
    }
    else
    {
        // Duplicate of data already delivered (seq < expected). As an RC
        // responder must, answer it with an ACK of the current expected PSN:
        // otherwise a lost final ACK leaves the sender retransmitting the same
        // window forever after each timeout (go-back-N).
        return RX_DUPLICATE;
    }
}

void
RdmaHw::AddHeader(Ptr<Packet> p, uint16_t protocolNumber)
{
    PppHeader ppp;
    ppp.SetProtocol(EtherToPpp(protocolNumber));
    p->AddHeader(ppp);
}

uint16_t
RdmaHw::EtherToPpp(uint16_t proto)
{
    switch (proto)
    {
    case 0x0800:
        return 0x0021; // IPv4
    case 0x86DD:
        return 0x0057; // IPv6
    default:
        NS_ASSERT_MSG(false, "PPP Protocol number not defined!");
    }
    return 0;
}

void
RdmaHw::RecoverQueue(Ptr<RdmaQueuePair> qp)
{
    qp->snd_nxt = qp->snd_una;
    InitRto(qp);
}

void
RdmaHw::QpComplete(Ptr<RdmaQueuePair> qp)
{
    if (m_enable_rto)
    {
        qp->m_rtoEvent.Cancel();
    }
    NS_ASSERT(!m_qpCompleteCallback.IsNull());

    uint32_t nic_idx = GetNicIdxOfQp(qp);
    {
#ifdef NS3_MTP
        MtpInterface::CriticalSection cs;
#endif
        m_nic[nic_idx].dev->m_rdmaEQ->RemoveFinishedQps();
    }

    QpStopCC(qp);

    // This callback will log info
    // It may also delete the rxQp on the receiver
    m_qpCompleteCallback(qp);

    qp->m_congestionControl = nullptr;
    // qp->m_notifyAppFinish();

    // delete the qp
    DeleteQueuePair(qp);
}

void
RdmaHw::RecvComplete(Ptr<RdmaRxQueuePair> rxQp)
{
    // qp->m_messages.front().m_notifyAppFinish();
    // callback
    if (!m_recvCompleteCallback.IsNull())
    {
        const RdmaRxQueuePair::RdmaMessage msg = rxQp->m_messages.front();
        rxQp->m_messages.pop();
        m_recvCompleteCallback(rxQp, msg);
    }
}

void
RdmaHw::QpCompleteMessage(Ptr<RdmaQueuePair> qp)
{
    // qp->m_messages.front().m_notifyAppFinish();
    // callback
    const RdmaQueuePair::RdmaMessage msg = qp->m_messages.front();
    qp->FinishMessage();

    if (!m_messageCompleteCallback.IsNull())
    {
        m_messageCompleteCallback(qp, msg);
    }
    if (!qp->m_messages.empty())
    {
        // Have more messages to send
        // std::cout<<"at "<<Simulator::Now().GetTimeStep()<<"ns, qp src:"<<qp->m_src<<"
        // dst:"<<qp->m_dest<<" port:"<<qp->sport<<" dport:"<<qp->dport<<" has more messages to
        // send\n";
        qp->m_lastMessageStartTime = Simulator::Now();
        qp->m_messages.front().m_startSeq = qp->snd_nxt;
        uint32_t nic_idx = GetNicIdxOfQp(qp);
        m_nic[nic_idx].dev->TriggerTransmit();
    }
}

void
RdmaHw::SetLinkDown(Ptr<QbbNetDevice> dev)
{
    printf("RdmaHw: node:%u a link down\n", m_node->GetId());
}

void
RdmaHw::AddTableEntry(Ipv4Address& dstAddr, uint32_t intf_idx, bool is_nvswitch)
{
    uint32_t dip = dstAddr.Get();
    if (is_nvswitch == false)
    {
        m_rtTable[dip].push_back(intf_idx);
    }
    else
    {
        m_rtTable_nxthop_nvswitch[dip].push_back(intf_idx);
    }
}

void
RdmaHw::ClearTable()
{
    m_rtTable.clear();
    m_rtTable_nxthop_nvswitch.clear();
}

void
RdmaHw::RedistributeQp()
{
    // clear old qpGrp
    for (uint32_t i = 0; i < m_nic.size(); i++)
    {
        if (m_nic[i].dev == NULL)
        {
            continue;
        }
        m_nic[i].qpGrp->Clear();
    }

    // redistribute qp
    for (auto& it : m_qpMap)
    {
        Ptr<RdmaQueuePair> qp = it.second;
        uint32_t nic_idx = GetNicIdxOfQp(qp);
        m_nic[nic_idx].qpGrp->AddQp(qp);
        // Notify Nic
        m_nic[nic_idx].dev->ReassignedQp(qp);
    }
}

Ptr<Packet>
RdmaHw::GetNxtPacket(Ptr<RdmaQueuePair> qp)
{
    if (!qp->m_retx.empty() && !qp->m_messages.empty())
    {
        const uint64_t s = *qp->m_retx.begin();
        qp->m_retx.erase(qp->m_retx.begin());
        const auto& msg = qp->m_messages.front();
        const uint64_t end = msg.m_startSeq + msg.m_size;
        const uint32_t sz = static_cast<uint32_t>(std::min<uint64_t>(m_mtu, end > s ? end - s : 1));
        Ptr<Packet> rp = GenDataPacket(qp, sz, true, static_cast<int64_t>(s));
        if (ActiveMeasurement::Get().IsOpp())
            ActiveMeasurement::Get().HostDataSent();
        else if (ActiveMeasurement::Get().IsSs() && msg.m_measFlow != 0)
        {
            SsFlowTag t;
            t.flow = msg.m_measFlow;
            t.last = msg.m_measLast && s + sz >= end;
            rp->AddPacketTag(t);
        }
        qp->m_ipid++;
        if (qp->m_rtoEvent.IsExpired())
            InitRto(qp);
        return rp;
    }
    uint64_t payload_size = qp->GetBytesLeft();
    if ((uint64_t)m_mtu < payload_size)
    {
        payload_size = m_mtu;
    }
    Ptr<Packet> p = GenDataPacket(qp, payload_size);
    if (ActiveMeasurement::Get().IsOpp())
        ActiveMeasurement::Get().HostDataSent();
    else if (ActiveMeasurement::Get().IsSs() && !qp->m_messages.empty()
             && qp->m_messages.front().m_measFlow != 0)
    {
        const auto& msg = qp->m_messages.front();
        SsFlowTag t;
        t.flow = msg.m_measFlow;
        t.last = msg.m_measLast && qp->snd_nxt + payload_size >= msg.m_startSeq + msg.m_size;
        p->AddPacketTag(t);
    }

    // update state
    qp->snd_nxt += payload_size;
    // std::cout << "current snd_nxt is: " << qp->snd_nxt << ", the window is: " << qp->m_win <<
    // std::endl;
    qp->m_ipid++;

    // This will trigger retransmission in case the packet is not acknowledged in time
    if (qp->m_rtoEvent.IsExpired())
    {
        InitRto(qp);
    }

    // return
    return p;
}

void RdmaHw::InitRto(Ptr<RdmaQueuePair> qp)
{
    // Was `if (!m_enable_rto)`, which armed the retransmit timer only when the
    // feature was switched OFF, while QpComplete cancels it only when the
    // feature is ON. The two guards contradicted each other, so neither setting
    // of RTO gave working timeout recovery: RTO 0 armed timers that were never
    // cancelled (and a stale one suppresses arming for the next message on a
    // reused QP, via the IsExpired() gate in GenDataPacket), RTO 1 armed none at
    // all. Now both guards agree and RTO 1 means what it says.
    if (m_enable_rto)
    {
        // if (qp->m_rtoEvent.IsRunning())
        // {
        qp->m_rtoEvent.Cancel();
        // }
        if (/*qp->GetBytesLeft() > 0 ||*/ qp->m_baseRtt > 0 && qp->snd_nxt > qp->snd_una)
        {
            // FIXME determine proper timeout value
            qp->m_rtoEvent = Simulator::Schedule(NanoSeconds(30 * qp->m_baseRtt), &RdmaHw::RtoHandler, this, qp);
        }
    }
}

void RdmaHw::RtoHandler(Ptr<RdmaQueuePair> qp)
{
    if (qp->snd_nxt > qp->snd_una) {  // still have unacked data
        //printf("RtoHandler RecoverQueue for %u -> %u, flow_id %lu, left %lu, snd_nxt %lu, snd_una %lu, %lu\n", qp->m_src, qp->m_dest, qp->m_messages.front().m_flow_id, qp->GetBytesLeft(), qp->snd_nxt, qp->snd_una, Simulator::Now().GetTimeStep());
        if (m_retxMode == SELECTIVE_REPEAT)
        {
            qp->QueueMissing(m_mtu);
            InitRto(qp);
        }
        else
        {
            RecoverQueue(qp);
        }
        uint32_t nic_idx = GetNicIdxOfQp(qp);
        m_nic[nic_idx].dev->TriggerTransmit();
    }
}

void
RdmaHw::RecordExpectedFlowHits(const std::vector<uint16_t>& path,
                                uint32_t sip,
                                uint32_t dip,
                                uint16_t sport,
                                uint16_t dport,
                                uint8_t proto)
{
    if (path.empty())
        return;
    FlowKey5Tuple flow{sip, dip, sport, dport, proto};
    for (uint16_t nodeId : path)
    {
        Ptr<Node> node = NodeList::GetNode(nodeId);
        if (node->GetNodeType() == 1) // real switches only; NVSwitches (2) and the dst host (0) are skipped
            m_expectedFlowHits[nodeId][flow]++;
    }
}

uint32_t
RdmaHw::GetPeerNodeIdOfNic(uint32_t nicIdx)
{
    if (nicIdx >= m_nic.size() || !m_nic[nicIdx].dev)
        return UINT32_MAX;
    Ptr<Channel> ch = m_nic[nicIdx].dev->GetChannel();
    if (!ch)
        return UINT32_MAX;
    for (std::size_t i = 0; i < ch->GetNDevices(); i++)
    {
        Ptr<NetDevice> d = ch->GetDevice(i);
        if (d != m_nic[nicIdx].dev && d->GetNode())
            return d->GetNode()->GetId();
    }
    return UINT32_MAX;
}

uint32_t
RdmaHw::GetNicIdxByPeer(uint32_t peer)
{
    for (uint32_t i = 0; i < m_nic.size(); i++)
    {
        if (m_nic[i].dev && GetPeerNodeIdOfNic(i) == peer)
            return i;
    }
    return UINT32_MAX;
}

void
RdmaHw::SendMeasPacket(Ptr<Packet> p, uint32_t nicIdx, uint32_t pfcClass)
{
    if (nicIdx >= m_nic.size() || !m_nic[nicIdx].dev)
        return;
    if (pfcClass == 0)
        m_nic[nicIdx].dev->RdmaEnqueueHighPrioQ(p);
    else
    {
        m_nic[nicIdx].dev->GetRdmaQueue()->m_measPfcClass = pfcClass;
        m_nic[nicIdx].dev->RdmaEnqueueMeasQ(p);
    }
    m_nic[nicIdx].dev->TriggerTransmit();
}

void
RdmaHw::NotifyFlowAnnounce(Ptr<RdmaQueuePair> qp, uint64_t flow, uint64_t pkts)
{
    if (ActiveMeasurement::Get().IsSs())
        ActiveMeasurement::Get().HostFlowAnnounce(this, qp, flow, pkts);
}

uint16_t
RdmaHw::LookupTelemetryIdx(const std::vector<std::pair<uint16_t, uint16_t>>* idx,
                            uint16_t switchId)
{
    if (!idx)
        return TelemetryHeader::NO_INDEX;
    // Sorted by switch id and short (one entry per real switch on the flow's
    // DAG), so a linear scan over one or two cache lines beats hashing.
    for (const auto& e : *idx)
    {
        if (e.first == switchId)
            return e.second;
        if (e.first > switchId)
            break;
    }
    return TelemetryHeader::NO_INDEX;
}

bool
RdmaHw::BuildTelemetryHeader(const std::vector<uint16_t>& path,
                              const std::vector<std::pair<uint16_t, uint16_t>>* idx,
                              uint8_t l4Proto,
                              TelemetryHeader& out)
{
    // path is the complete path [firstSwitch, ..., dstHost]; the trailing
    // destination host gets no field, so numFields == path.size() - 1 and the
    // last field belongs to the last switch, which is the one that resolves
    // the final segment. Field k lines up with path position k, which is what
    // makes ch.tel.idx[ch.srh.ptr] the reading switch's own index.
    if (!idx || idx->empty() || path.size() < 2)
        return false;
    if (path.size() - 1 > TelemetryHeader::maxHops)
        return false; // cannot happen while maxHops == SrHeader::maxSegments
    out.SetNextHeader(l4Proto);
    out.SetNumFields(static_cast<uint8_t>(path.size() - 1));
    for (size_t k = 0; k + 1 < path.size(); k++)
        out.SetField(static_cast<uint8_t>(k), LookupTelemetryIdx(idx, path[k]));
    return true;
}

Ptr<Packet> RdmaHw::GenDataPacket(Ptr<RdmaQueuePair> qp, uint32_t pkt_size, bool recordExpectedHits, int64_t seq)
{
    Ptr<Packet> p = Create<Packet>(pkt_size);
    // add SimpleSeqTsHeader
    SimpleSeqTsHeader seqTs;
    seqTs.SetSeq(seq >= 0 ? static_cast<uint64_t>(seq) : qp->snd_nxt);
    seqTs.SetPG(qp->m_pg);
    p->AddHeader(seqTs);
    // add udp header
    UdpHeader udpHeader;
    udpHeader.SetDestinationPort(qp->dport);
    udpHeader.SetSourcePort(qp->sport);
    p->AddHeader(udpHeader);
    // Source Routing Header, between the IP header and UDP, mirroring an
    // IPv6 extension header. A fresh call per packet (never cached on the
    // qp), so packets of the same flow can be sprayed across different
    // equal-cost paths.
    uint8_t l4Proto = 0x11;
    if (m_sourceRouting && !m_sourceRouteCb.IsNull())
    {
        // Hand the path builder the switch this packet will ACTUALLY land on --
        // the far end of the NIC GetNicIdxOfQp picks -- so path[0] is true rather
        // than sampled. On a dual-ToR topology the two differ about half the time.
        const uint32_t firstHop = GetPeerNodeIdOfNic(GetNicIdxOfQp(qp));
        const bool prio = !qp->m_messages.empty() &&
                          ActiveMeasurement::Get().SsPrioritized(firstHop, qp->m_messages.front().m_measFlow);
        std::vector<uint16_t> path =
            m_sourceRouteCb(IpToNodeId(qp->sip.Get()), IpToNodeId(qp->dip.Get()), firstHop,
                            (uint64_t(l4Proto) << 32) | (uint64_t(qp->sport) << 16) | qp->dport, prio);
        if (!path.empty())
        {
            // Record against the real protocol (0x11) before it's possibly
            // overwritten to the SRH sentinel below, and using the full path
            // (path[0] is the implicit first hop, never part of the wire
            // segments) -- see RecordExpectedFlowHits/FLOW_HIT_ORACLE_PLAN.md.
            if (m_expectedFlowHitTracking && recordExpectedHits)
            {
                RecordExpectedFlowHits(path,
                                        qp->sip.Get(),
                                        qp->dip.Get(),
                                        qp->sport,
                                        qp->dport,
                                        l4Proto);
            }
            // The segment list now carries the FULL path, first hop included, so every
                // switch can identify itself as segs[ptr-1]. ptr therefore starts at 1:
                // at 0 the first switch would read its own id, which is not in its
                // neighbour table, and drop the packet.
                std::vector<uint16_t> segs(path.begin(), path.end());
            if (segs.size() >= 2)
            {
                // Telemetry goes on first so it ends up *between* the SRH and
                // the real L4 header: AddHeader prepends, and the SRH must stay
                // immediately after the IPv4 header (the switch fast paths find
                // it at a hard-coded offset).
                uint8_t inner = l4Proto;
                if (m_telemetryFlowIndex)
                {
                    // The header is attached even for the sizing-only packet
                    // (recordExpectedHits == false, see the m_mtu call in
                    // AddQueuePair): that packet exists to measure how big a
                    // full-MTU packet is for the token bucket, so it has to
                    // carry the same bytes a real one would. Only the
                    // *counters* are gated, because it is never transmitted
                    // and no switch will ever see it.
                    TelemetryHeader tel;
                    if (BuildTelemetryHeader(path, qp->m_telIdx, inner, tel))
                    {
                        p->AddHeader(tel);
                        inner = TelemetryHeader::PROTO_NUMBER;
                        if (recordExpectedHits)
                            m_telemetryStamped++;
                    }
                    else if (recordExpectedHits)
                    {
                        m_telemetryUnstamped++;
                        if (!qp->m_telIdx)
                            m_telemetryMisses[FlowKey5Tuple{qp->sip.Get(),
                                                            qp->dip.Get(),
                                                            qp->sport,
                                                            qp->dport,
                                                            l4Proto}]++;
                    }
                }
                SrHeader srh;
                srh.SetNextHeader(inner);
                srh.SetPtr(1);
                srh.SetSegments(segs);
                p->AddHeader(srh);
                l4Proto = SrHeader::PROTO_NUMBER;
            }
        }
    }
    // add ipv4 header
    Ipv4Header ipHeader;
    ipHeader.SetSource(qp->sip);
    ipHeader.SetDestination(qp->dip);
    ipHeader.SetProtocol(l4Proto);
    ipHeader.SetPayloadSize(p->GetSize());
    ipHeader.SetTtl(64);
    // nvls <-> ToS, ToS = 1 -> NVLS enable
    if (qp->nvls_enable == 1)
    {
        ipHeader.SetTos(4);
    }
    else
    {
        ipHeader.SetTos(0);
    }
    ipHeader.SetIdentification(qp->m_ipid);
    p->AddHeader(ipHeader);
    // add ppp header
    PppHeader ppp;
    ppp.SetProtocol(0x0021); // EtherToPpp(0x800), see point-to-point-net-device.cc
    p->AddHeader(ppp);

    return p;
}

void
RdmaHw::PktSent(Ptr<RdmaQueuePair> qp, Ptr<Packet> pkt, Time interframeGap)
{
    qp->lastPktSize = pkt->GetSize();
    qp->m_congestionControl->PktSent(qp, pkt);
    qp->m_rate = qp->m_congestionControl->m_ccRate;
    UpdateNextAvail(qp, interframeGap, pkt->GetSize());
}

void
RdmaHw::UpdateNextAvail(Ptr<RdmaQueuePair> qp, Time interframeGap, uint32_t pkt_size)
{
    Time sendingTime;
    if (m_rateBound)
    {
        sendingTime = interframeGap + qp->m_rate.CalculateBytesTxTime(pkt_size);
    }
    else
    {
        sendingTime = interframeGap + qp->m_max_rate.CalculateBytesTxTime(pkt_size);
    }
    qp->m_nextAvail = Simulator::Now() + sendingTime;
}

void
RdmaHw::ChangeRate(Ptr<RdmaQueuePair> qp, DataRate new_rate)
{
#if 1
    Time sendingTime = qp->m_rate.CalculateBytesTxTime(qp->lastPktSize);
    Time new_sendintTime = new_rate.CalculateBytesTxTime(qp->lastPktSize);
    qp->m_nextAvail = qp->m_nextAvail + new_sendintTime - sendingTime;
    // update nic's next avail event
    uint32_t nic_idx = GetNicIdxOfQp(qp);
    m_nic[nic_idx].dev->UpdateNextAvail(qp->m_nextAvail);
#endif

    // change to new rate
    qp->m_rate = new_rate;
}

/**
 * when nic send a packet, update the bytes it has sent
 */
void
RdmaHw::UpdateTxBytes(uint32_t port_id, uint64_t bytes)
{
    tx_bytes[port_id] += bytes;
}

/**
 * output format:
 * time, host_id, port_id, bandwidth
 */
void
RdmaHw::PrintHostBW(FILE* bw_output, uint32_t bw_mon_interval)
{
    for (uint32_t i = 0; i < m_nic.size(); ++i)
    {
        if (tx_bytes[i] == last_tx_bytes[i])
        {
            continue;
        }
        double bw = (tx_bytes[i] - last_tx_bytes[i]) * 8 * 1e6 / (bw_mon_interval); // bit/s
        bw = bw * 1.0 / 1e9;                                                        // Gbps
        fprintf(bw_output,
                "%lu, %u, %u, %f\n",
                Simulator::Now().GetTimeStep(),
                m_node->GetId(),
                i,
                bw);
        fflush(bw_output);
        last_tx_bytes[i] = tx_bytes[i];
    }
}

/**
 * output format:
 * time, src, dst, sport, dport, size, rate
 */
void
RdmaHw::PrintQPRate(FILE* rate_output)
{
    std::unordered_map<uint64_t, Ptr<RdmaQueuePair>>::iterator it = m_qpMap.begin();
    for (; it != m_qpMap.end(); it++)
    {
        Ptr<RdmaQueuePair> qp = it->second;
        uint64_t key = it->first;
        // if (qp->m_rate.GetBitRate() == last_qp_rate[key])
        // {
        //     continue;
        // }
        fprintf(rate_output,
                "%lu, %u, %u, %u, %u, %lu, %lu\n",
                Simulator::Now().GetTimeStep(),
                qp->m_src,
                qp->m_dest,
                qp->sport,
                qp->dport,
                qp->snd_nxt - qp->m_messages.front().m_startSeq,
                qp->m_rate.GetBitRate());
        fflush(rate_output);
        last_qp_rate[key] = qp->m_rate.GetBitRate();
    }
}

/**
 * output format:
 * time, src, dst, sport, dport, size, cnp_number
 */
void
RdmaHw::PrintQPCnpNumber(FILE* cnp_output)
{
    std::unordered_map<uint64_t, Ptr<RdmaQueuePair>>::iterator it = m_qpMap.begin();
    for (; it != m_qpMap.end(); it++)
    {
        Ptr<RdmaQueuePair> qp = it->second;
        uint64_t key = it->first;
        if (qp_cnp[key] != last_qp_cnp[key])
        {
            fprintf(cnp_output,
                    "%lu, %u, %u, %u, %u, %lu, %u\n",
                    Simulator::Now().GetTimeStep(),
                    qp->m_src,
                    qp->m_dest,
                    qp->sport,
                    qp->dport,
                    qp->m_messages.front().m_size,
                    qp_cnp[key]);
            fflush(cnp_output);
            last_qp_cnp[key] = qp_cnp[key];
        }
    }
}
} // namespace ns3
