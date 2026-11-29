// Copyright (c) 2026 The SideBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_DRIVECHAIN_PARENTCHAIN_H
#define BITCOIN_DRIVECHAIN_PARENTCHAIN_H

#include <drivechain/deposit.h>
#include <drivechain/withdrawal.h>
#include <sync.h>
#include <util/fs.h>
#include <uint256.h>

#include <condition_variable>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

class CBlockIndex;
class ChainstateManager;

/**
 * The node's view of the parent chain (ECX), for deposits and withdrawals.
 *
 * The view follows the parent chain's best chain through a DepositSource
 * (the parent chain's bip300301_enforcer) and keeps this chain's deposits on
 * it, and its withdrawal bundles' events.
 *
 * The view numbers the deposits itself (Deposit::sequence): a deposit's
 * number is its position among the slot's deposits on the best chain, in
 * chain order (block height, then the order the source lists a block's
 * deposits in, its transaction order), from 0.  The enforcer's own sequence
 * numbers aren't used: its versions number deposits differently (v1.0.1 gives
 * two in one block the same number, later ones count deposits apart from
 * withdrawals), while they report the same deposits in the same order.
 * Validation checks deposit and bundle outcome transactions against it.  When
 * the parent chain reorgs and an event changes or disappears, blocks that
 * recorded events it no longer has are invalidated (reversibly, see
 * BLOCK_FAILED_PARENT_CHAIN), and made valid again if a later reorg brings
 * their events back.
 */
namespace drivechain {

/** Blocks on top of a parent chain block after which deposits and bundle
 *  outcomes in it are no longer checked again: a parent chain reorg deeper
 *  than this is not undone automatically.  */
static constexpr int DEPOSIT_FINALITY_DEPTH{100};
/** The parent chain's target block interval, in seconds.  */
static constexpr int64_t PARENT_CHAIN_BLOCK_SPACING{10 * 60};

/** The source of a node's information about the parent chain could not
 *  answer (unreachable, not synced, malformed reply).  Not a verdict on any
 *  block: validation waits and tries again.  */
struct DepositSourceError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/** A parent chain block header.  */
struct ParentHeader {
    uint256 hash;
    uint256 prev;
    int height{0};
};

/** A deposit into this chain's slot, in a parent chain block.  */
struct DepositEvent {
    /** The parent chain block containing it.  */
    uint256 block_hash;
    int height{0};
    /** Its number is the view's (see ParentChainView): 0 from a source.  */
    Deposit deposit;

    /** The same deposit with the same number, wherever it was mined.  */
    bool SameAs(const DepositEvent& other) const { return deposit == other.deposit; }
};

/** Something that happened to one of this chain's withdrawal bundles on the
 *  parent chain.  */
struct BundleEvent {
    enum class Kind {
        /** Proposed (M3).  */
        SUBMITTED,
        /** Paid out (M6).  */
        SUCCEEDED,
        /** Expired.  */
        FAILED,
    };

    uint256 m6id;
    Kind kind{Kind::SUBMITTED};
    /** The parent chain block it happened in.  */
    uint256 block_hash;
    int height{0};
    /** For a success, the block of this chain its M6 commits to, if it's one
     *  of this chain's M6s.  */
    std::optional<BundleCommitment> commitment;

    /** The same event, wherever it happened.  */
    bool SameAs(const BundleEvent& other) const { return m6id == other.m6id && kind == other.kind; }
};

/** A slot's events in a range of parent chain blocks, in chain order (a
 *  block's deposits in its transaction order).  */
struct ParentEvents {
    std::vector<DepositEvent> deposits;
    std::vector<BundleEvent> bundles;
};

/** Raw access to the parent chain, as its enforcer serves it.  Methods throw
 *  DepositSourceError when they can't answer.  */
class DepositSource
{
public:
    virtual ~DepositSource() = default;

    /** The tip of the parent chain's best chain.  */
    virtual ParentHeader GetTip() = 0;

    /** The header of `hash` and up to `max_ancestors` of its ancestors,
     *  newest first.  Empty if `hash` is unknown.  */
    virtual std::vector<ParentHeader> GetHeaders(const uint256& hash, uint32_t max_ancestors) = 0;

    /** The events of `slot` in the blocks after `start` (or from genesis) up
     *  to and including `end`.  */
    virtual ParentEvents GetEvents(uint8_t slot, const std::optional<uint256>& start, const uint256& end) = 0;

    /** Have the parent chain's block producer propose (M3) a withdrawal
     *  bundle for `slot`.  */
    virtual void ProposeWithdrawalBundle(uint8_t slot, const CTransaction& blinded_m6) = 0;

    /** Turn off the block producer's automatic votes for withdrawal bundles,
     *  for every slot: it votes only for the bundles it is told to
     *  (SetBundleAck).  */
    virtual void DisableAutomaticBundleVotes() = 0;

    /** The bundles of `slot` the block producer is told to vote for.  */
    virtual std::vector<uint256> GetBundleAcks(uint8_t slot) = 0;

    /** Tell the block producer to vote for bundle `m6id` of `slot` (`ack`),
     *  or no longer to.  It forgets an ACK for a bundle that isn't pending on
     *  the parent chain when it builds a block.  */
    virtual void SetBundleAck(uint8_t slot, const uint256& m6id, bool ack) = 0;
};

/** What the view knows about the event a deposit or bundle outcome
 *  transaction records.  */
enum class DepositStatus {
    /** On the best chain with enough confirmations, and it matches.  */
    OK,
    /** Not on the best chain as far as the view knows: not seen yet, or gone
     *  in a reorg.  */
    UNKNOWN,
    /** On the best chain and matching, but with too few confirmations.  */
    TOO_SHALLOW,
    /** The view knows something else: another deposit for the number, or
     *  the other outcome for the bundle.  */
    MISMATCH,
};

class ParentChainView
{
public:
    /** `manage_votes`: see VoteForBundle.  `file`: where Save keeps the view
     *  for Load (none if empty).  `parent_genesis`: the genesis block of the
     *  parent chain network to follow (see CheckNetwork).  */
    ParentChainView(DepositSource& source, uint8_t slot, int min_depth, bool manage_votes = false, fs::path file = {},
                    std::optional<uint256> parent_genesis = std::nullopt);

    /** Whether the source follows the parent chain network the view is for:
     *  whether it has its genesis block (true without one).  Throws
     *  DepositSourceError if it can't tell.  */
    bool CheckNetwork() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Catch up with the parent chain's best chain, once the source is found
     *  to follow the right network (CheckNetwork).  Throws
     *  DepositSourceError.  */
    void Update() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Start from the view Save kept, so that the first Update only catches
     *  up from its tip, rather than loading all of the parent chain's events.
     *  Returns false if there is none (or it is unreadable, or for another
     *  slot): the first Update then loads them all.  Before any Update.  */
    bool Load() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Keep the view in its file, for Load.  Returns false on failure.  */
    bool Save() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** The lowest deposit number whose deposit an Update changed or removed
     *  since the last call (0 after the first Update, so a starting node
     *  checks what it credited before), or nullopt.  */
    std::optional<uint64_t> TakeChanges() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether an Update moved to a new tip since the last call.  */
    bool TakeTipChanged() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** The parent chain tip the view is at (nullopt before an Update).  */
    std::optional<ParentHeader> Tip() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Deposit number `sequence`, if the view has it, and whether it has
     *  enough confirmations.  */
    std::optional<std::pair<Deposit, bool>> NextDeposit(uint64_t sequence) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether deposit transaction `tx` credits the deposit the view has for
     *  its number.  */
    DepositStatus CheckDeposit(const CTransaction& tx) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether deposit number `sequence` is in a parent chain block
     *  DEPOSIT_FINALITY_DEPTH deep or deeper.  */
    bool IsFinal(uint64_t sequence) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** The deposits from number `sequence` on that can be credited now, in
     *  order: up to the first one without enough confirmations.  */
    std::vector<Deposit> ConfirmedDeposits(uint64_t sequence) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether an Update changed or removed a bundle event since the last
     *  call (true after the first Update).  */
    bool TakeBundleChanges() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** How bundle `m6id` ended (its first success or failure on the best
     *  chain), and whether that has enough confirmations.  */
    std::optional<std::pair<BundleOutcome, bool>> BundleOutcomeOf(const uint256& m6id) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether bundle outcome transaction `tx` records how its bundle ended.  */
    DepositStatus CheckBundleOutcome(const CTransaction& tx) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Whether bundle `m6id` ended in a parent chain block
     *  DEPOSIT_FINALITY_DEPTH deep or deeper.  */
    bool IsOutcomeFinal(const uint256& m6id) const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** The block of this chain the parent chain paid out a bundle from last
     *  (with enough confirmations): valid chains contain it.  */
    std::optional<BundleCommitment> Checkpoint() const EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** Propose withdrawal bundle `blinded_m6` to the parent chain, unless it
     *  was proposed since the view last moved to a new tip, or the view knows
     *  how it ended (proposing it again could pay it out twice).  Throws
     *  DepositSourceError.  */
    void ProposeBundle(const CTransaction& blinded_m6) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

    /** If the view manages the votes of the parent chain's block producer
     *  (for its miners): have it vote for bundle `m6id` alone, or for none of
     *  this slot's (nullopt).  It turns off the producer's automatic votes,
     *  which would back bundles a reorg of this chain replaced; ACKs `m6id`
     *  once it is pending on the parent chain; and withdraws ACKs for the
     *  slot's other bundles.  Asks the producer again only once the view
     *  moved to a new tip, or for another bundle.  Throws
     *  DepositSourceError.  */
    void VoteForBundle(const std::optional<uint256>& m6id) EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

private:
    DepositSource& m_source;
    const uint8_t m_slot;
    const int m_min_depth;
    const bool m_manage_votes;
    const fs::path m_file;
    const std::optional<uint256> m_parent_genesis;

    mutable Mutex m_mutex;
    /** Whether CheckNetwork found the source on the right network.  */
    bool m_network_checked GUARDED_BY(m_mutex){false};
    /** Whether an Update happened since the node started.  */
    bool m_started GUARDED_BY(m_mutex){false};
    std::optional<ParentHeader> m_tip GUARDED_BY(m_mutex);
    /** The recent part of the best chain, by height.  */
    std::map<int, uint256> m_headers GUARDED_BY(m_mutex);
    /** The deposits on the best chain, by number (their index).  */
    std::vector<DepositEvent> m_deposits GUARDED_BY(m_mutex);
    /** In chain order.  */
    std::vector<BundleEvent> m_bundle_events GUARDED_BY(m_mutex);
    std::optional<uint64_t> m_changed GUARDED_BY(m_mutex);
    bool m_bundles_changed GUARDED_BY(m_mutex){false};
    bool m_tip_changed GUARDED_BY(m_mutex){false};
    /** The bundle last proposed, if the view hasn't moved since.  */
    std::optional<uint256> m_proposed GUARDED_BY(m_mutex);
    /** The bundle last logged as proposed.  */
    uint256 m_announced GUARDED_BY(m_mutex);
    /** Whether the block producer's automatic bundle votes are off.  */
    bool m_automatic_votes_off GUARDED_BY(m_mutex){false};
    /** The tip and bundle the producer's votes were last set for.  */
    std::optional<std::pair<uint256, std::optional<uint256>>> m_voted GUARDED_BY(m_mutex);
    /** The bundle last logged as voted for.  */
    std::optional<uint256> m_announced_vote GUARDED_BY(m_mutex);

    int Depth(int height) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_tip->height - height; }
    /** The event ending bundle `m6id`, if any.  */
    const BundleEvent* Outcome(const uint256& m6id) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
};

/** Whether a chain ending at `index` lacks the `checkpoint` block: it reaches
 *  the checkpoint's height with another block.  */
bool ViolatesCheckpoint(const CBlockIndex& index, const std::optional<BundleCommitment>& checkpoint);

/** Bring the node in line with its view of the parent chain: invalidate the
 *  active chain's blocks that record deposits or bundle outcomes the parent
 *  chain no longer has, or that lack its checkpoint, make valid again blocks
 *  whose events are back, and propose (and vote for) the pending withdrawal
 *  bundle.  */
void SyncWithParentChain(ChainstateManager& chainman);

/** Runs SyncWithParentChain on a thread of its own, whenever triggered.  Not
 *  on the scheduler's thread: a reorg waits for the validation callbacks
 *  queued, which that thread runs.  */
class ParentChainSync
{
public:
    explicit ParentChainSync(ChainstateManager& chainman);
    /** Stops the thread.  */
    ~ParentChainSync();

    /** Have the thread run SyncWithParentChain (again) soon.  */
    void Trigger() EXCLUSIVE_LOCKS_REQUIRED(!m_mutex);

private:
    ChainstateManager& m_chainman;
    Mutex m_mutex;
    std::condition_variable m_cv;
    bool m_triggered GUARDED_BY(m_mutex){false};
    bool m_stop GUARDED_BY(m_mutex){false};
    std::thread m_thread;
};

} // namespace drivechain

#endif // BITCOIN_DRIVECHAIN_PARENTCHAIN_H
