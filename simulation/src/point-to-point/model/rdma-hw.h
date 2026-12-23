#ifndef RDMA_HW_H
#define RDMA_HW_H

#include "pint.h"
#include "qbb-net-device.h"
#include "rdma-congestion-ops.h"

#include <ns3/custom-header.h>
#include <ns3/node.h>
#include <ns3/tag.h>
#include <ns3/rdma-queue-pair.h>
#include <ns3/rdma.h>
#include <ns3/telemetry-header.h>

#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ns3
{

// Selective Repeat: PSN an ACK reports as received out of order (its 4 B are in the ACK size).
class RdmaSackTag : public Tag
{
  public:
    static TypeId GetTypeId(void)
    {
        static TypeId tid = TypeId("ns3::RdmaSackTag").SetParent<Tag>().AddConstructor<RdmaSackTag>();
        return tid;
    }
    TypeId GetInstanceTypeId(void) const override { return GetTypeId(); }
    uint32_t GetSerializedSize(void) const override { return 8; }
    void Serialize(TagBuffer i) const override { i.WriteU64(psn); }
    void Deserialize(TagBuffer i) override { psn = i.ReadU64(); }
    void Print(std::ostream& os) const override { os << "SACK " << psn; }
    uint64_t psn = 0;
};

class RdmaQueuePair;
class RdmaQueuePairGroup;
class RdmaRxQueuePair;
class RdmaCongestionOps;

// 5-tuple identifying a flow, used as the key for RdmaHw::m_expectedFlowHits
// (see RecordExpectedFlowHits below). Ordered (operator<) rather than hashed
// so the oracle dump comes out in a stable, deterministic order -- useful
// since its whole purpose is being diffed against another dataset.
struct FlowKey5Tuple
{
    uint32_t sip, dip;
    uint16_t sport, dport;
    uint8_t proto;

    bool operator<(const FlowKey5Tuple& o) const
    {
        return std::tie(sip, dip, sport, dport, proto) <
               std::tie(o.sip, o.dip, o.sport, o.dport, o.proto);
    }
};

struct RdmaInterfaceMgr
{
    // The QbbDevice dev contains many qps in qpGrp
    Ptr<QbbNetDevice> dev;
    Ptr<RdmaQueuePairGroup> qpGrp;

    RdmaInterfaceMgr()
        : dev(NULL),
          qpGrp(NULL)
    {
    }

    RdmaInterfaceMgr(Ptr<QbbNetDevice> _dev)
    {
        dev = _dev;
    }
};

class RdmaHw : public Object
{
  public:
    static TypeId GetTypeId(void);
    RdmaHw();

    Ptr<Node> m_node;
    uint32_t m_mtu;
    double m_nack_interval;
    uint32_t m_chunk;
    uint32_t m_ack_interval;
    size_t m_max_out_of_seq;
    bool m_var_win;
    bool m_rateBound;
    bool m_sourceRouting;
    uint32_t m_total_pause_times;
    uint32_t m_paused_times;
    /** list of running nic controlled by this RdmaHw */
    std::vector<RdmaInterfaceMgr> m_nic;
    /** mapping from uint64_t to qp */
    std::unordered_map<uint64_t, Ptr<RdmaQueuePair>> m_qpMap;
    /** mapping from uint64_t to rx qp */
    std::unordered_map<uint64_t, Ptr<RdmaRxQueuePair>> m_rxQpMap;
    /** map from ip address (u32) to possible ECMP port (index of dev) */
    std::unordered_map<uint32_t, std::vector<int>> m_rtTable;
    /**
     * map from ip address (u32) to possible ECMP port (index of dev)
     * connected to nvswitch
     */
    std::unordered_map<uint32_t, std::vector<int>> m_rtTable_nxthop_nvswitch;
    /**
     * uesed for routing; if src and dst in the same server, then
     * communicate by nvswitch.
     */
    uint32_t m_gpus_per_server;
    uint32_t nvls_enable;
    std::set<uint32_t> nvswitch_set;

    // callback triggered when a qp finishes
    typedef Callback<void, Ptr<RdmaQueuePair>> QpCompleteCallback;
    QpCompleteCallback m_qpCompleteCallback;
    // callback triggered when the src sends the last packet of a message
    typedef Callback<void, Ptr<RdmaQueuePair>, const RdmaQueuePair::RdmaMessage&>
        SendCompleteCallback;
    SendCompleteCallback m_sendCompleteCallback;
    // callback triggered when the dst sends the ack to the last packet of a message
    typedef Callback<void, Ptr<RdmaRxQueuePair>, const RdmaRxQueuePair::RdmaMessage&>
        RecvCompleteCallback;
    RecvCompleteCallback m_recvCompleteCallback;
    // callback triggered when the src receives the ack to the last packet of a message
    typedef Callback<void, Ptr<RdmaQueuePair>, const RdmaQueuePair::RdmaMessage&>
        MessageCompleteCallback;
    MessageCompleteCallback m_messageCompleteCallback;
    // Builds the Source Routing Header segment list (node id of the switch,
    // or final destination host, at each hop) for a packet from src node id
    // to dst node id. RdmaHw lives in
    // the ns-3 core library and has no visibility into the astra-sim ns3
    // frontend's global routing tables (common.h's nextHop/nbr2if), so
    // path lookup is injected from outside via this callback rather than
    // called directly -- see astra-sim's common.h::BuildSourceRoute, which
    // is what gets registered here. Called fresh for every packet (never
    // cached on the QP), so packets of the same flow can be sprayed across
    // different equal-cost paths.
    // (srcNodeId, dstNodeId, firstHopNodeId). The third argument is the node the
    // packet will actually reach first, resolved from the NIC this QP transmits
    // from -- not a guess. UINT32_MAX means "unknown, sample one".
    typedef Callback<std::vector<uint16_t>, uint32_t, uint32_t, uint32_t, uint64_t, bool>
        SourceRouteCallback;
    SourceRouteCallback m_sourceRouteCb;
    void SetSourceRouteCb(SourceRouteCallback cb)
    {
        m_sourceRouteCb = cb;
    }

    // Expected-switch-hit oracle: gated by ENABLE_EXPECTED_FLOW_HIT_TRACKING.
    // For every source-routed packet this host itself originates (data or
    // ACK/NACK), records "+1" against every real switch (node type == 1;
    // NVSwitches and the destination host are excluded) on the path that
    // packet is about to take, keyed by the packet's own 5-tuple. Unlike
    // path construction (SourceRouteCallback above), this needs nothing
    // from the astra-sim frontend -- only NodeList::GetNode()/GetNodeType(),
    // both plain ns-3-core APIs -- so it's a direct method call, not a
    // callback. Kept as a private-to-this-host map (not a shared/global
    // structure): each RdmaHw instance is only ever touched by the one
    // thread that owns its node's ns-3 MTP logical process, so no locking
    // is needed. See claude_reports/FLOW_HIT_ORACLE_PLAN.md.
    bool m_expectedFlowHitTracking;
    std::map<uint16_t, std::map<FlowKey5Tuple, uint64_t>> m_expectedFlowHits;
    const std::map<uint16_t, std::map<FlowKey5Tuple, uint64_t>>& GetExpectedFlowHits() const
    {
        return m_expectedFlowHits;
    }
    void RecordExpectedFlowHits(const std::vector<uint16_t>& path,
                                 uint32_t sip,
                                 uint32_t dip,
                                 uint16_t sport,
                                 uint16_t dport,
                                 uint8_t proto);

    // ---- Telemetry flow index -------------------------------------------
    // See claude_reports/TELEMETRY_FLOW_INDEX_PLAN.md. Gated by
    // ENABLE_TELEMETRY_FLOW_INDEX; only ever attaches a header to packets
    // that already carry an SRH, because field k is indexed by the SRH's own
    // pointer (see telemetry-header.h).
    bool m_telemetryFlowIndex;
    bool m_telemetryOnAcks;

    // Resolves a 5-tuple to that flow's [(switchId, index)] list, or nullptr
    // if the presimulation's flow list does not contain it. Injected from the
    // astra-sim frontend for the same reason SourceRouteCallback is: the
    // index table lives in common.h, which this submodule cannot see. The
    // returned pointer is borrowed and stays valid for the whole run.
    typedef Callback<const std::vector<std::pair<uint16_t, uint16_t>>*,
                     uint32_t,
                     uint32_t,
                     uint16_t,
                     uint16_t,
                     uint8_t>
        TelemetryIndexCallback;
    TelemetryIndexCallback m_telemetryIndexCb;
    void SetTelemetryIndexCb(TelemetryIndexCallback cb)
    {
        m_telemetryIndexCb = cb;
    }

    // This flow's index at `switchId`, or TelemetryHeader::NO_INDEX when the
    // flow has none there (an NVSwitch hop, or a switch off its DAG). A short
    // linear scan: `idx` holds one entry per real switch on the flow's DAG,
    // typically well under two dozen, contiguous and sorted by switch id.
    // Node id on the far end of the link this NIC plugs into, i.e. the switch (or
    // NVSwitch) a packet sent from it lands on. UINT32_MAX if unresolvable.
    uint32_t GetPeerNodeIdOfNic(uint32_t nicIdx);
    uint32_t GetNicIdxByPeer(uint32_t peer);
    void SendMeasPacket(Ptr<Packet> p, uint32_t nicIdx, uint32_t pfcClass);
    void NotifyFlowAnnounce(Ptr<RdmaQueuePair> qp, uint64_t flow, uint64_t pkts);

    static uint16_t LookupTelemetryIdx(const std::vector<std::pair<uint16_t, uint16_t>>* idx,
                                       uint16_t switchId);

    // Builds the telemetry header for one packet about to be sent along
    // `path` (the complete path from BuildSourceRoute, including the trailing
    // destination host). Returns false if nothing should be attached.
    bool BuildTelemetryHeader(const std::vector<uint16_t>& path,
                              const std::vector<std::pair<uint16_t, uint16_t>>* idx,
                              uint8_t l4Proto,
                              TelemetryHeader& out);

    // Diagnostics, dumped per host at the end of the run. A miss is a packet
    // whose flow was not in the presimulation's list at all; it is counted and
    // the packet goes out unstamped, never asserted on -- a run with
    // known-incomplete telemetry is worth far more than one that aborts.
    uint64_t m_telemetryStamped = 0;
    uint64_t m_telemetryUnstamped = 0;
    std::map<FlowKey5Tuple, uint64_t> m_telemetryMisses;
    const std::map<FlowKey5Tuple, uint64_t>& GetTelemetryMisses() const
    {
        return m_telemetryMisses;
    }
    uint64_t GetTelemetryStamped() const
    {
        return m_telemetryStamped;
    }
    uint64_t GetTelemetryUnstamped() const
    {
        return m_telemetryUnstamped;
    }

    // for monitor
    /** <port_id, tx_bytes> */
    std::vector<uint64_t> tx_bytes;
    /** key of qp ---> received cnp number */
    std::unordered_map<uint64_t, uint32_t> qp_cnp;
    /** last sampling value <port_id, tx_bytes> */
    std::vector<uint64_t> last_tx_bytes;
    /** last sampling value key of qp ---> received cnp number */
    std::unordered_map<uint64_t, uint32_t> last_qp_cnp;
    /** last sampling value key of qp ---> sending rate */
    std::unordered_map<uint64_t, uint64_t> last_qp_rate;

    void UpdateTxBytes(uint32_t port_id, uint64_t bytes);
    void PrintHostBW(FILE* bw_output, uint32_t bw_mon_interval);
    void PrintQPRate(FILE* rate_output);
    void PrintQPCnpNumber(FILE* cnp_output);

    // nvls
    void enable_nvls();
    void disable_nvls();
    void add_nvswitch(uint32_t nvswitch_id);

    void SetNode(Ptr<Node> node);
    /**
     * setup shared data and callbacks with the QbbNetDevice
     * @param cb callback invoked when the QP has finished and is going to be destroyed
     * @param send_cb callback invoked whenever the sender sends the last packet of a message
     * @param recv_cb callback invoked whenever the receiver receives the last packet of a message
     * @param message_cb callback invoked whenever the sender receives the last ack of a message
     */
    void Setup(QpCompleteCallback cb,
               SendCompleteCallback send_cb,
               RecvCompleteCallback recv_cb,
               MessageCompleteCallback message_cb);
    /**
     * Get the lookup key for m_qpMap
     * @param dip
     * @param sport
     * @param pg
     * @return
     */
    static uint64_t GetQpKey(uint32_t dip,
                             uint16_t sport,
                             uint16_t pg);
    Ptr<RdmaQueuePair> GetQp(uint32_t dip, uint16_t sport, uint16_t pg);
    uint32_t GetNicIdxOfQp(Ptr<RdmaQueuePair> qp);
    Ptr<QbbNetDevice> GetNicOfQp(Ptr<RdmaQueuePair> qp) {
        return m_nic[GetNicIdxOfQp(qp)].dev;
    }
    Ptr<RdmaQueuePair> AddQueuePair(uint32_t src,
                                    uint32_t dest,
                                    uint64_t size,
                                    uint16_t pg,
                                    Ipv4Address _sip,
                                    Ipv4Address _dip,
                                    uint16_t _sport,
                                    uint16_t _dport,
                                    uint32_t win,
                                    uint64_t baseRtt,
                                    Callback<void> notifyAppFinish,
                                    Callback<void> notifyAppSent);
    void DeleteQueuePair(Ptr<RdmaQueuePair> qp);

    /**
     * Get the receiver-side QP
     */
    Ptr<RdmaRxQueuePair> GetRxQp(uint32_t sip,
                                 uint32_t dip,
                                 uint16_t sport,
                                 uint16_t dport,
                                 uint16_t pg,
                                 bool create);
    /**
     * Get the NIC index of the receiver-side QP
     */
    uint32_t GetNicIdxOfRxQp(Ptr<RdmaRxQueuePair> q);
    void DeleteRxQp(uint32_t dip, uint16_t pg, uint16_t dport);
    void UpdateRxQPLastSeq(Ptr<RdmaQueuePair> qp);

    int ReceiveUdp(Ptr<Packet> p, CustomHeader& ch);
    int ReceiveCnp(Ptr<Packet> p, CustomHeader& ch);
    /**
     * Handle both ACK and NACK
     */
    int ReceiveAck(Ptr<Packet> p, CustomHeader& ch); // handle both ACK and NACK
    /**
     * Callback function that the QbbNetDevice should use when receive packets.
     * Only NIC can call this function. And do not call this upon PFC.
     */
    int Receive(Ptr<Packet> p, CustomHeader& ch);

    void PCIePause(uint32_t nic_idx, uint32_t qIndex);
    void PCIeResume(uint32_t nic_idx, uint32_t qIndex);
    void EnablePause();
    bool enable_pcie_pause;
    bool m_enable_rto;
    enum RetransmissionMode
    {
        GO_BACK_N,        // resend from the first unacknowledged packet
        GO_BACK_ZERO,     // resend from the start of its chunk (L2_CHUNK_SIZE)
        SELECTIVE_REPEAT, // resend only packets not ACKed or SACKed
    };
    RetransmissionMode m_retxMode;

    void CheckandSendQCN(Ptr<RdmaRxQueuePair> q);
    // what the receiver does with an arriving data packet
    enum RxAction
    {
        RX_OOO_STORED,    // ahead of a gap, kept: no reply
        RX_ACK,           // in order: ACK
        RX_NACK,          // ahead of a gap, not kept: NACK the expected PSN
        RX_OOO_DUPLICATE, // ahead of a gap, already kept: no reply
        RX_NO_REPLY,      // NACK suppressed (NACK_GEN_INTERVAL)
        RX_IN_ORDER,      // in order, ACK later (L2_ACK_INTERVAL)
        RX_DUPLICATE,     // already delivered: re-ACK the expected PSN
        RX_SACK,          // ahead of a gap, kept (SELECTIVE_REPEAT): ACK + SACK
    };
    RxAction ReceiverCheckSeq(uint64_t seq, Ptr<RdmaRxQueuePair> q, uint32_t size, bool ooo_recursion);
    void AddHeader(Ptr<Packet> p, uint16_t protocolNumber);
    static uint16_t EtherToPpp(uint16_t protocol);

    void QpStartCC(Ptr<RdmaQueuePair> qp);
    void QpStopCC(Ptr<RdmaQueuePair> qp);

    void RecoverQueue(Ptr<RdmaQueuePair> qp);
    void QpComplete(Ptr<RdmaQueuePair> qp);
    void QpCompleteMessage(Ptr<RdmaQueuePair> qp);
    void SetLinkDown(Ptr<QbbNetDevice> dev);

    int SendPacketComplete(Ptr<Packet> p, CustomHeader& ch);
    void RecvComplete(Ptr<RdmaRxQueuePair> rxQp);
    void SendComplete(Ptr<RdmaQueuePair> qp);

    // call this function after the NIC is setup
    void AddTableEntry(Ipv4Address& dstAddr, uint32_t intf_idx, bool is_nvswitch);
    void ClearTable();
    void RedistributeQp();

    /**
     * Get the next packet to send, inc snd_nxt
     */
    Ptr<Packet> GetNxtPacket(Ptr<RdmaQueuePair> qp);
    Ptr<Packet> GenDataPacket(Ptr<RdmaQueuePair> qp,
                              uint32_t pkt_size,
                              bool recordExpectedHits = true,
                              int64_t seq = -1);
    void PktSent(Ptr<RdmaQueuePair> qp, Ptr<Packet> pkt, Time interframeGap);
    void UpdateNextAvail(Ptr<RdmaQueuePair> qp, Time interframeGap, uint32_t pkt_size);
    void ChangeRate(Ptr<RdmaQueuePair> qp, DataRate new_rate);

    void InitRto(Ptr<RdmaQueuePair> qp);
    void RtoHandler(Ptr<RdmaQueuePair> qp);

    /******************************
     * Congestion control relevant
     *****************************/

    /**
     * Rate of additive increase
     */
    DataRate m_rai;

    /**
     * Rate of hyper-additive increase
     */
    DataRate m_rhai;

    /**
     * Min sending rate
     */
    DataRate m_minRate;
    uint32_t m_cc_mode;
    using ConfigEntry = std::pair<std::string, Ptr<AttributeValue>>;

    /**
     * Specific congestion control config for this node
     */
    std::vector<ConfigEntry> m_cc_configs;

    enum NicCoalesceMethod
    {
        PER_IP,
        PER_QP
    };

    class NicPerIpTableEntry : public Object
    {
      public:
        static TypeId GetTypeId(void)
        {
            static TypeId tid = TypeId("ns3::RdmaHw::NicPerIpTableEntry").SetParent<Object>();
            return tid;
        }

        NicPerIpTableEntry()
        {
            qpNum = 0;
        }

        Ptr<RdmaCongestionOps> m_congestionControl;
        uint32_t qpNum;
    };

    NicCoalesceMethod m_nic_coalesce_method;
    std::vector<std::unordered_map<uint32_t, Ptr<NicPerIpTableEntry>>> m_nic_peripTable;

    /**
     * key of qp (perQP) | key of nicIdx of qp (perIP) ---> last time send cnp
     */
    std::unordered_map<uint64_t, Time> m_cnpTable;

    /**
     * cnp interval
     */
    Time m_cnp_interval;
};

} /* namespace ns3 */

#endif /* RDMA_HW_H */
