// Active measurement over SRv6 spraying: OmniPath Ping (OPP).
#ifndef ACTIVE_MEASUREMENT_H
#define ACTIVE_MEASUREMENT_H

#include "ns3/event-id.h"
#include "ns3/nstime.h"
#include "ns3/packet.h"
#include "ns3/ptr.h"
#include "ns3/simulator.h"
#include "ns3/tag.h"

#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace ns3
{

class RdmaHw;
class RdmaQueuePair;
class CustomHeader;

struct MeasLink
{
    static constexpr uint32_t NONE = 0xFFFFFFFFu;
    uint32_t from = NONE;
    uint32_t to = NONE;

    MeasLink() = default;
    MeasLink(uint32_t a, uint32_t b) : from(a), to(b) {}
    bool Valid() const { return from != NONE; }
    bool operator==(const MeasLink& o) const { return from == o.from && to == o.to; }
    bool operator<(const MeasLink& o) const
    {
        return from != o.from ? from < o.from : to < o.to;
    }
};

struct MeasFlowKey
{
    uint32_t sip = 0, dip = 0;
    uint16_t sport = 0, dport = 0;
    uint64_t flow = 0;
    bool operator==(const MeasFlowKey& o) const
    {
        return sip == o.sip && dip == o.dip && sport == o.sport && dport == o.dport && flow == o.flow;
    }
    bool operator<(const MeasFlowKey& o) const
    {
        if (sip != o.sip) return sip < o.sip;
        if (dip != o.dip) return dip < o.dip;
        if (sport != o.sport) return sport < o.sport;
        if (dport != o.dport) return dport < o.dport;
        return flow < o.flow;
    }
};

struct MeasFlowKeyHash
{
    size_t operator()(const MeasFlowKey& k) const
    {
        uint64_t a = (uint64_t(k.sip) << 32) | k.dip;
        uint64_t b = (uint64_t(k.sport) << 16) | k.dport;
        return std::hash<uint64_t>()((a * 0x9E3779B97F4A7C15ull ^ b) + k.flow * 0xC2B2AE3D27D4EB4Full);
    }
};

class MeasTopology
{
  public:
    virtual ~MeasTopology() {}
    virtual std::vector<std::vector<uint16_t>> Paths(uint32_t firstHop, uint32_t dst) = 0;
    virtual std::map<std::pair<uint32_t, uint32_t>, double> SprayDistribution(uint32_t firstHop,
                                                                              uint32_t dst) = 0;
};

enum class MeasType
{
    NONE = 0,
    OPP = 1,
    SPRAYSENSE = 2
};

struct MeasConfig
{
    MeasType type = MeasType::NONE;
    uint64_t startUs = 0;              // MEAS_START
    uint64_t endUs = 2100000000;       // MEAS_END
    uint64_t periodUs = 10000;         // MEAS_PERIOD
    uint16_t ackPg = 0;

    uint32_t oppProbeSize = 100;       // OPP_PROBE_SIZE
    uint32_t oppMIntra = 10;           // OPP_M_INTRA
    uint32_t oppMInter = 10;           // OPP_M_INTER
    uint32_t oppMInterPod = 1;         // OPP_M_INTER_POD
    uint32_t oppMSwitchless = 1;       // OPP_M_SWITCHLESS
    uint64_t oppTExpireNs = 10000000;  // OPP_T_EXPIRE
    uint64_t oppTQDelayNs = 100000;    // OPP_T_QDELAY
    uint64_t oppIdleStopUs = 1000000;  // OPP_IDLE_STOP
    uint64_t oppHostDelayNs = 0;       // OPP_HOST_PROC_DELAY
    std::set<std::pair<uint32_t, uint32_t>> oppPairs;  // OPP_PAIRS [(src,dst),...] (empty = all QPs)

    bool ssPrioritize = true;          // SS_PRIORITIZE
    uint32_t ssPrioQueue = 1;          // SS_PRIORITY_QUEUE
    double ssSensitivity = 4.0;        // SS_SENSITIVITY
    bool ssSensitivityExplicit = false;
    double ssMinPkts = 10000;          // SS_MIN_PKTS_PER_PATH
    uint32_t ssAnnounceSize = 17;      // SS_ANNOUNCE_SIZE
    uint64_t ssResetUs = 60000000;     // SS_RESET_INTERVAL (1 min default, Paper §3.4/§4.1)
    uint32_t ssMinReports = 2;         // SS_LOCALIZE_MIN_REPORTS
};

class OppTag : public Tag
{
  public:
    static TypeId GetTypeId(void);
    TypeId GetInstanceTypeId(void) const override;
    uint32_t GetSerializedSize(void) const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    uint8_t isAck = 0;
    uint8_t isPhase2 = 0;
    uint32_t tokenId = 0;
    uint32_t tokenSeq = 0;
    uint8_t remHop = 0;
    uint64_t prevQDelay = 0;
    MeasLink prevLink;
    uint64_t enqTime = 0;
    uint32_t covered = 0;
    uint32_t acked = 0;
    uint64_t maxQDelay = 0;
    MeasLink congLink;
    MeasLink faultyLink;
    uint32_t faultyNext = MeasLink::NONE;
    uint8_t loop = 0;
};

class SsMarkTag : public Tag
{
  public:
    static TypeId GetTypeId(void);
    TypeId GetInstanceTypeId(void) const override;
    uint32_t GetSerializedSize(void) const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    uint32_t srcLeaf = 0;
    uint8_t origPg = 0;
    uint8_t prioritized = 0;
};

class SsAnnounceTag : public Tag
{
  public:
    static TypeId GetTypeId(void);
    TypeId GetInstanceTypeId(void) const override;
    uint32_t GetSerializedSize(void) const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    MeasFlowKey key;
    uint64_t nPkts = 0;
    uint32_t srcLeaf = 0;
};

// Simulation-only: flow id and last-packet bit of a data packet (QP + PSN on the wire).
class SsFlowTag : public Tag
{
  public:
    static TypeId GetTypeId(void);
    TypeId GetInstanceTypeId(void) const override;
    uint32_t GetSerializedSize(void) const override { return 9; }
    void Serialize(TagBuffer i) const override
    {
        i.WriteU64(flow);
        i.WriteU8(last);
    }
    void Deserialize(TagBuffer i) override
    {
        flow = i.ReadU64();
        last = i.ReadU8();
    }
    void Print(std::ostream& os) const override { os << "SS-FLOW " << flow; }

    uint64_t flow = 0;
    uint8_t last = 0;
};

class ActiveMeasurement
{
  public:
    // OPP probe / ACK markers in the RoCE PSN field (reserved BTH bits in the paper).
    static const uint64_t OPP_MARK = 1ull << 63;
    static const uint64_t OPP_ACK_MARK = 1ull << 62;
    static const uint8_t SS_ANNOUNCE_PROTO = 0xFA;

    static ActiveMeasurement& Get();

    MeasConfig cfg;
    MeasTopology* topo = nullptr;

    bool IsOpp() const { return cfg.type == MeasType::OPP; }
    bool IsSs() const { return cfg.type == MeasType::SPRAYSENSE; }
    bool InWindow() const;

    void Setup(const std::string& outFile, const std::string& reportFile);
    void Finish();

    bool HostReceive(RdmaHw* hw, Ptr<Packet> p, CustomHeader& ch);
    void HostFlowAnnounce(RdmaHw* hw, Ptr<RdmaQueuePair> qp, uint64_t flow, uint64_t pkts);
    void HostDataSent()
    {
        m_lastDataNs.store(Simulator::Now().GetNanoSeconds(), std::memory_order_seq_cst);
        if (m_dormant.load(std::memory_order_seq_cst))
            WakeDormantRacks();
    }

    static Ptr<Packet> BuildUdpPacket(uint32_t sip,
                                      uint32_t dip,
                                      uint16_t sport,
                                      uint16_t dport,
                                      uint16_t pg,
                                      uint64_t seq,
                                      const std::vector<uint16_t>& segs,
                                      uint32_t wireSize);
    static uint32_t NodeIdOfIp(uint32_t ip) { return (ip >> 8) & 0xffff; }

    std::set<uint32_t> LastSwitches(uint32_t firstHop, uint32_t dst);

    void SsAnnounceAtDstLeaf(uint32_t dstLeaf, const SsAnnounceTag& a);
    void SsCount(uint32_t dstLeaf, uint32_t upstream, const MeasFlowKey& k, bool last);
    void SsDiscardFlow(const MeasFlowKey& k, const char* reason);
    void SsSelect(uint32_t leaf, uint64_t flow);
    bool SsPrioritized(uint32_t leaf, uint64_t flow);
    void SsEvent(uint32_t leaf, const char* what, const MeasFlowKey& k, uint32_t dstLeaf);

    void OppReportCacheSize(uint32_t sw, uint32_t entries);
    void OppCountSwitchPacket(bool ack)
    {
        if (ack)
            m_oppSwitchAcks.fetch_add(1, std::memory_order_relaxed);
        else
            m_oppSwitchProbes.fetch_add(1, std::memory_order_relaxed);
    }

    std::mutex m_mutex;

  private:
    ActiveMeasurement() = default;
    FILE* m_out = nullptr;
    FILE* m_rep = nullptr;
    std::atomic<uint64_t> m_lastDataNs{0};
    std::atomic<bool> m_dormant{false};
    std::set<uint32_t> m_dormantRacks;
    void WakeDormantRacks();
    uint64_t m_lastNs = 0;

    struct OppTask
    {
        uint32_t host, nic, firstHop, dstHost, dstTor, group;
        MeasFlowKey key;
        uint16_t pg;
    };
    struct OppRack
    {
        uint32_t tor;
        std::vector<uint32_t> hosts;
        uint64_t round = 0;
        Time start;
        uint32_t outstanding = 0, tasks = 0;
        std::map<uint32_t, std::map<uint32_t, std::deque<OppTask>>> queue;
        std::map<uint32_t, std::map<uint32_t, std::vector<uint32_t>>> pool;
        uint32_t ok = 0, loss = 0, cong = 0, loops = 0;
    };
    struct OppPending
    {
        OppTask task;
        uint32_t rack, token;
        Time sent;
        uint32_t nPaths;
        std::vector<std::vector<uint16_t>> paths;
        EventId timer;
        bool isPhase2 = false;
        std::set<uint32_t> phase2Switches;
    };
    std::map<uint32_t, OppRack> m_racks;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> m_groupId;
    std::vector<std::vector<uint32_t>> m_groupTokens;
    std::vector<uint32_t> m_tokenSeq;
    std::map<std::pair<uint32_t, uint32_t>, OppPending> m_oppPending;
    std::set<std::pair<uint32_t, uint32_t>> m_oppPairsSeen;
    std::map<uint32_t, uint32_t> m_oppCachePeak;
    uint64_t m_oppProbes = 0, m_oppAcksHost = 0, m_oppTasksDone = 0;
    std::atomic<uint64_t> m_oppSwitchProbes{0}, m_oppSwitchAcks{0};

    void OppStartRound(uint32_t tor);
    void OppDispatch(OppRack& r, uint32_t host, uint32_t group);
    void OppInject(OppRack& r, const OppTask& t, uint32_t token);
    void OppSendProbes(uint32_t token, uint32_t seq);
    void OppTaskTimeout(uint32_t token, uint32_t seq);
    void OppTaskDone(uint32_t token, uint32_t seq, const OppTag* ack);
    void OppReplyAck(uint32_t host, Ptr<Packet> ack, uint32_t peer);
    void OppScheduleNext(uint32_t tor);
    uint32_t OppGroup(uint32_t srcTor, const std::vector<std::vector<uint16_t>>& paths);
    bool m_switchless = false;

    struct SsRecord
    {
        SsAnnounceTag a;
        uint32_t dstHost = 0;
        uint64_t nPkts = 0;
        std::map<std::pair<uint32_t, uint32_t>, double> prob;
        std::map<std::pair<uint32_t, uint32_t>, uint64_t> cnt;
        bool done = false;
        bool discarded = false;
        bool counted = false;
        uint64_t total = 0;
        Time announced;
    };
    struct SsAcc
    {
        double lambda = 0;
        uint64_t count = 0;
        uint32_t flows = 0;
    };
    struct SsReport
    {
        uint32_t srcLeaf, dstLeaf;
        std::set<MeasLink> links;
    };
    std::unordered_map<MeasFlowKey, SsRecord, MeasFlowKeyHash> m_ssRec;
    std::map<std::tuple<uint32_t, uint32_t, uint32_t>, SsAcc> m_ssAcc;
    std::map<MeasLink, std::vector<SsReport>> m_ssReports;
    std::map<uint32_t, uint64_t> m_ssSelected;
    std::set<MeasLink> m_ssLocalized;
    uint64_t m_ssAnnounceSent = 0, m_ssTests = 0, m_ssFails = 0, m_ssAnnounces = 0, m_ssMeasured = 0;

    void SsFinalize(SsRecord& r);
    std::set<MeasLink> SsLinksVia(uint32_t srcLeaf, uint32_t up, uint32_t dstLeaf, uint32_t dstHost);
    void SsLocalize(const SsReport& rep);
};

}

#endif /* ACTIVE_MEASUREMENT_H */
