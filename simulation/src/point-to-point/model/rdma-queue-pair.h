#ifndef RDMA_QUEUE_PAIR_H
#define RDMA_QUEUE_PAIR_H

#include <ns3/data-rate.h>
#include <ns3/event-id.h>
#include <ns3/int-header.h>
#include <ns3/ipv4-address.h>
#include <ns3/object.h>
#include <ns3/packet.h>

#include <mutex>
#include <queue>
#include <set>
#include <utility>
#include <vector>

namespace ns3
{
class RdmaCongestionOps;

class RdmaQueuePair : public Object
{
  public:
    Time startTime;
    Ipv4Address sip, dip;
    uint16_t sport, dport;
    uint32_t m_src, m_dest;
    uint64_t snd_nxt, snd_una; // next seq to send, the highest unacked seq
    std::set<uint64_t> m_sacked;
    std::set<uint64_t> m_retx;
    uint16_t m_pg;
    uint16_t m_ipid;
    uint32_t m_win;      // bound of on-the-fly packets
    uint64_t m_baseRtt;  // base RTT of this qp
    DataRate m_max_rate; // max rate
    bool m_var_win;      // variable window size
    Time m_nextAvail;    //< Soonest time of next send
    uint32_t wp;         // current window of packets
    uint32_t lastPktSize;
    Callback<void> m_notifyAppFinish;
    Callback<void> m_notifyAppSent;

    // Telemetry flow index (claude_reports/TELEMETRY_FLOW_INDEX_PLAN.md):
    // this flow's [(switchId, index)] list, sorted by switchId, covering every
    // real switch on its shortest-path DAG. Resolved once when the QP is
    // created and never per packet -- the 5-tuple is fixed for a QP's whole
    // life, only the path varies. BORROWED, not owned: it points into the
    // frontend's telemetry_index, which is built before Simulator::Run() and
    // never mutated afterwards, so this needs no locking and no per-host copy.
    // nullptr means the presimulation's flow list did not contain this flow;
    // empty means the flow has no real switch on its path (NVSwitch-only),
    // and in both cases no telemetry header is attached.
    const std::vector<std::pair<uint16_t, uint16_t>>* m_telIdx = nullptr;
    /******************************
     * runtime states
     *****************************/
    uint32_t nvls_enable;
    DataRate m_rate; //< Current rate
    Ptr<RdmaCongestionOps> m_congestionControl;
    EventId m_rtoEvent;

    /***********
     * methods
     **********/
    static TypeId GetTypeId(void);
    RdmaQueuePair(uint16_t pg,
                  Ipv4Address _sip,
                  Ipv4Address _dip,
                  uint16_t _sport,
                  uint16_t _dport);
    void SetWin(uint32_t win);
    void SetBaseRtt(uint64_t baseRtt);
    void SetVarWin(bool v);
    void SetAppNotifyCallback(Callback<void> notifyAppFinish);
    void SetAppSentCallback(Callback<void> notifyAppSent);

    uint64_t GetBytesLeft();
    uint32_t GetSrc();
    uint32_t GetDest();
    void SetSrc(uint32_t src);
    void SetDest(uint32_t dest);
    uint32_t GetHash(void);
    bool Acknowledge(uint64_t ack);
    void Sack(uint64_t psn);
    void QueueMissing(uint32_t mtu);
    void QueueRetx(uint64_t psn);
    uint64_t GetOnTheFly();
    bool IsWinBound();
    /**
     * \brief window size calculated from m_rate
     */
    uint64_t GetWin();
    /**
     * \brief check if there are no more messages to send
     */
    bool IsFinished();
    void UpdateRate();

    /***********
     * tokens
     **********/
    class TokenBucket {
    public:
        int64_t m_tokens; // bytes
        int64_t m_tokensMax; // bytes
        Time m_lastTokenStamp;
        void Update(Time now, DataRate rate) {
            if (m_tokens < m_tokensMax) {
                int64_t delta = std::round((now - m_lastTokenStamp).GetSeconds() *
                    rate.GetBitRate() / 8); // bytes
                m_tokens = std::min(m_tokens + delta, m_tokensMax);
                m_lastTokenStamp = now;
            }
        }
        void Init(int64_t initToken, Time now, int64_t tokensMax){
            m_tokens = initToken;
            m_lastTokenStamp = now;
            m_tokensMax = tokensMax;
        }
        bool hasEnoughTokens(uint32_t bytes) {
            return m_tokens >= bytes;
        }
        void consumeTokens(uint32_t bytes) {
            m_tokens -= bytes; // token could be negative
            // this bucket will consume tokens only when hasEnoughTokens(min(TOKEN_PER_ROUND, lastPacketSize))
        }
    };
    TokenBucket m_tokenBucket;

    /***********
     * messages
     **********/
    class RdmaMessage {
    public:
        uint64_t m_size;
        uint64_t m_startSeq;
        uint64_t m_flow_id;
        uint64_t m_tag;
        uint64_t m_measFlow = 0;
        bool m_measLast = false;
        /** prevents triggering SendComplete callback multiple times in case of retransmissions */
        bool m_sent = false;
        Callback<void> m_notifyAppFinish;
        Callback<void> m_notifyAppSent;
    };
    std::queue<RdmaMessage> m_messages;
    std::mutex m_mutex;
    Time m_lastMessageStartTime;
    void PushMessage(uint64_t size,
                     uint64_t flow_id,
                     uint64_t tag,
                     Callback<void> notifyAppFinish,
                     Callback<void> notifyAppSent);
    void FinishMessage();
    bool IsCurMessageFinished();
};

class RdmaRxQueuePair : public Object
{ // Rx side queue pair
  public:
    struct ECNAccount
    {
        uint16_t qIndex;
        uint8_t ecnbits;
        uint16_t qfb;
        uint16_t total;

        ECNAccount()
        {
            memset(this, 0, sizeof(ECNAccount));
        }
    };

    ECNAccount m_ecn_source;
    uint32_t sip, dip;
    uint16_t sport, dport;
    uint16_t m_ipid;
    uint32_t m_win;
    bool m_ooo;
    uint64_t ReceiverNextExpectedSeq;
    std::map<uint32_t, size_t> m_outOfSeqPackets;
    Time m_nackTimer;
    int32_t m_milestone_rx;
    uint32_t m_lastNACK;
    EventId QcnTimerEvent; // if destroy this rxQp, remember to cancel this timer

    // Telemetry index for the ACK/NACK direction of this QP -- i.e. the
    // reversed 5-tuple relative to the data packets this rxQp receives.
    // Resolved lazily on the first ACK built, then reused. See
    // RdmaQueuePair::m_telIdx for the ownership/locking argument.
    const std::vector<std::pair<uint16_t, uint16_t>>* m_telIdx = nullptr;
    bool m_telIdxResolved = false;

    class RdmaMessage {
    public:
        uint64_t m_size;
        uint64_t m_startSeq;
        uint64_t m_flow_id;
        uint64_t m_tag;
    };
    std::queue<RdmaMessage> m_messages;

    static TypeId GetTypeId(void);
    RdmaRxQueuePair();
    void PushMessage(uint64_t size, uint64_t flow_id, uint64_t tag);
    uint32_t GetHash(void);
};

class RdmaQueuePairGroup : public Object
{
  public:
    std::vector<Ptr<RdmaQueuePair>> m_qps;
    // std::vector<Ptr<RdmaRxQueuePair> > m_rxQps;

    static TypeId GetTypeId(void);
    RdmaQueuePairGroup(void);
    uint32_t GetN(void);
    Ptr<RdmaQueuePair> Get(uint32_t idx);
    Ptr<RdmaQueuePair> operator[](uint32_t idx);
    void AddQp(Ptr<RdmaQueuePair> qp);
    void RemoveQp(Ptr<RdmaQueuePair> qp);
    // void AddRxQp(Ptr<RdmaRxQueuePair> rxQp);
    /**
     * \warning This function itself is not thread safe. Using it within ExplicitCriticalSection.
     * \param rr_last the last rr index. It will be updated to the correct position after removing.
     */
    void RemoveFinishedQps(uint32_t &rr_last);
    void Clear(void);
};

} // namespace ns3

#endif /* RDMA_QUEUE_PAIR_H */
