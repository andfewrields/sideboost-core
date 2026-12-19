// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/miner.h>

#include <arith_uint256.h>
#include <bip300/messages.h>
#include <bip300/producer.h>
#include <bip300/state.h>
#include <chain.h>
#include <chainparams.h>
#include <common/args.h>
#include <consensus/amount.h>
#include <consensus/consensus.h>
#include <consensus/devtax.h>
#include <consensus/merkle.h>
#include <consensus/params.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <drivechain/deposit.h>
#include <drivechain/parentchain.h>
#include <drivechain/withdrawal.h>
#include <interfaces/types.h>
#include <node/blockstorage.h>
#include <node/kernel_notifications.h>
#include <node/mining_args.h>
#include <node/mining_types.h>
#include <policy/feerate.h>
#include <policy/policy.h>
#include <pow.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <sync.h>
#include <tinyformat.h>
#include <txgraph.h>
#include <txmempool.h>
#include <uint256.h>
#include <util/check.h>
#include <util/feefrac.h>
#include <util/log.h>
#include <util/result.h>
#include <util/signalinterrupt.h>
#include <util/time.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <versionbits.h>

#include <algorithm>
#include <compare>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <numeric>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace node {

void SetCoinbaseReward(CMutableTransaction& coinbase, CAmount block_reward, const Consensus::Params& consensus)
{
    const CScript dev_script(consensus.dev_tax_script.begin(), consensus.dev_tax_script.end());
    const CAmount tax{dev_script.empty() ? 0 : GetDevTax(block_reward)};
    coinbase.vout[0].nValue = block_reward - tax;
    const bool has_dev_output{!dev_script.empty() && coinbase.vout.size() > 1 && coinbase.vout[1].scriptPubKey == dev_script};
    if (tax > 0 && has_dev_output) {
        coinbase.vout[1].nValue = tax;
    } else if (tax > 0) {
        coinbase.vout.insert(coinbase.vout.begin() + 1, CTxOut{tax, dev_script});
    } else if (has_dev_output) {
        coinbase.vout.erase(coinbase.vout.begin() + 1);
    }
}

int64_t GetMinimumTime(const CBlockIndex* pindexPrev, const int64_t difficulty_adjustment_interval)
{
    int64_t min_time{pindexPrev->GetMedianTimePast() + 1};
    // Height of block to be mined.
    const int height{pindexPrev->nHeight + 1};
    // Account for BIP94 timewarp rule on all networks. This makes future
    // activation safer.
    if (height % difficulty_adjustment_interval == 0) {
        min_time = std::max<int64_t>(min_time, pindexPrev->GetBlockTime() - MAX_TIMEWARP);
    }
    // Account for the BIP54 Murch-Zawy rule on all networks: the last block of
    // a difficulty adjustment period may not be earlier than its first block.
    if (height % difficulty_adjustment_interval == difficulty_adjustment_interval - 1) {
        const int first_height{height - static_cast<int>(difficulty_adjustment_interval) + 1};
        const CBlockIndex* first_block{Assert(pindexPrev->GetAncestor(first_height))};
        min_time = std::max<int64_t>(min_time, first_block->GetBlockTime());
    }
    return min_time;
}

int64_t UpdateTime(CBlockHeader* pblock, const Consensus::Params& consensusParams, const CBlockIndex* pindexPrev)
{
    int64_t nOldTime = pblock->nTime;
    int64_t nNewTime{std::max<int64_t>(GetMinimumTime(pindexPrev, consensusParams.DifficultyAdjustmentInterval()),
                                       TicksSinceEpoch<std::chrono::seconds>(NodeClock::now()))};

    if (nOldTime < nNewTime) {
        pblock->nTime = nNewTime;
    }

    // Updating time can change work required on testnet:
    if (consensusParams.AllowMinDifficultyBlocks(pblock->GetBlockTime())) {
        pblock->nBits = GetNextWorkRequired(pindexPrev, pblock, consensusParams);
    }

    return nNewTime - nOldTime;
}

void RegenerateCommitments(CBlock& block, ChainstateManager& chainman)
{
    CMutableTransaction tx{*block.vtx.at(0)};
    tx.vout.erase(tx.vout.begin() + GetWitnessCommitmentIndex(block));
    block.vtx.at(0) = MakeTransactionRef(tx);

    const CBlockIndex* prev_block = WITH_LOCK(::cs_main, return chainman.m_blockman.LookupBlockIndex(block.hashPrevBlock));
    chainman.GenerateCoinbaseCommitment(block, prev_block);

    block.hashMerkleRoot = BlockMerkleRoot(block);
}

BlockAssembler::BlockAssembler(Chainstate& chainstate,
                               const CTxMemPool* mempool,
                               BlockCreateOptions options)
    : chainparams{chainstate.m_chainman.GetParams()},
      m_mempool{options.use_mempool ? mempool : nullptr},
      m_chainstate{chainstate},
      m_options{[&] {
          if (auto result{CheckMiningOptions(options, /*use_argnames=*/false)}; !result) {
              throw std::runtime_error(util::ErrorString(result).original);
          }
          auto flat{FlattenMiningOptions(std::move(options))};
          // The options were checked against the global maximums; the chain's
          // consensus limits may be lower.
          const Consensus::Params& consensus{chainstate.m_chainman.GetConsensus()};
          flat.block_max_weight = std::min<uint64_t>(*flat.block_max_weight, consensus.nMaxBlockWeight);
          flat.block_reserved_weight = std::min(*flat.block_reserved_weight, *flat.block_max_weight);
          flat.coinbase_output_max_additional_sigops = std::min<size_t>(flat.coinbase_output_max_additional_sigops, consensus.nMaxBlockSigOpsCost);
          return flat;
      }()}
{
}

void BlockAssembler::resetBlock()
{
    // Reserve space for fixed-size block header, txs count, and coinbase tx.
    nBlockWeight = *Assert(m_options.block_reserved_weight);
    nBlockSigOpsCost = m_options.coinbase_output_max_additional_sigops;

    // These counters do not include coinbase tx
    nBlockTx = 0;
    nFees = 0;

    m_sidechain_messages.clear();
    m_payouts.clear();
    m_bmm_requests.clear();
    m_max_difficulty_factor = 1;
}

std::unique_ptr<CBlockTemplate> BlockAssembler::CreateNewBlock()
{
    const auto time_start{SteadyClock::now()};

    resetBlock();

    pblocktemplate.reset(new CBlockTemplate());
    CBlock* const pblock = &pblocktemplate->block; // pointer for convenience

    // Add dummy coinbase tx as first transaction. It is skipped by the
    // getblocktemplate RPC and mining interface consumers must not use it.
    pblock->vtx.emplace_back();

    LOCK(::cs_main);
    CBlockIndex* pindexPrev = m_chainstate.m_chain.Tip();
    assert(pindexPrev != nullptr);
    nHeight = pindexPrev->nHeight + 1;

    const int32_t nChainId = chainparams.GetConsensus ().nAuxpowChainId;
    pblock->SetBaseVersion(4, nChainId);
    // FIXME: Active version bits after the always-auxpow fork!
    //pblock->nVersion = m_chainstate.m_chainman.m_versionbitscache.ComputeBlockVersion(pindexPrev, chainparams.GetConsensus());

    // -regtest only: allow overriding block.nVersion with
    // -blockversion=N to test forking scenarios
    if (chainparams.MineBlocksOnDemand()) {
        pblock->SetBaseVersion(gArgs.GetIntArg("-blockversion", pblock->GetBaseVersion()), nChainId);
    }

    pblock->nTime = TicksSinceEpoch<std::chrono::seconds>(NodeClock::now());
    m_lock_time_cutoff = pindexPrev->GetMedianTimePast();

    addDeposits();
    addBundleOutcome();
    addSidechainPart();

    if (m_mempool) {
        LOCK(m_mempool->cs);
        addMempoolTxs();
    }
    addPayouts();

    const auto time_1{SteadyClock::now()};

    m_last_block_num_txs = nBlockTx;
    m_last_block_weight = nBlockWeight;

    // Create coinbase transaction.
    CMutableTransaction coinbaseTx;

    // Construct coinbase transaction struct in parallel
    CoinbaseTx& coinbase_tx{pblocktemplate->m_coinbase_tx};
    coinbase_tx.version = coinbaseTx.version;

    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vin[0].nSequence = CTxIn::MAX_SEQUENCE_NONFINAL; // Make sure timelock is enforced.
    coinbase_tx.sequence = coinbaseTx.vin[0].nSequence;

    // Add an output that spends the full coinbase reward, but for the dev tax
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].scriptPubKey = m_options.coinbase_output_script;
    // Block subsidy + the fee treasury's payout, the block's fees added to it
    const auto block_reward{GetBlockReward(m_chainstate.CoinsTip(), nHeight, nFees, chainparams.GetConsensus())};
    if (!block_reward) throw std::runtime_error(strprintf("%s: fee treasury corrupt", __func__));
    SetCoinbaseReward(coinbaseTx, *block_reward, chainparams.GetConsensus());
    coinbase_tx.block_reward_remaining = coinbaseTx.vout[0].nValue;
    const bool dev_tax_output{coinbaseTx.vout.size() > 1};

    // Our sidechains' messages, and an M7 for each BMM request taken
    std::vector<CScript> sidechain_messages{std::move(m_sidechain_messages)};
    for (const CTransactionRef& tx : pblock->vtx | std::views::drop(1)) {
        if (const auto request{bip300::ParseBmmRequest(*tx)}) {
            sidechain_messages.push_back(bip300::MakeCoinbaseMessageScript(bip300::BmmAccept{request->slot, request->hash}));
        }
    }
    for (const CScript& message : sidechain_messages) coinbaseTx.vout.emplace_back(0, message);

    // Start the coinbase scriptSig with the block height as required by BIP34.
    // Mining clients are expected to append extra data to this prefix, so
    // increasing its length would reduce the space they can use and may break
    // existing clients.
    coinbaseTx.vin[0].scriptSig = CScript() << nHeight;
    // Set script_sig_prefix here, so IPC mining clients are not affected by
    // the optional scriptSig padding below. They provide their own extraNonce,
    // and in a typical setup a pool name or realistic extraNonce already makes
    // the scriptSig long enough.
    coinbase_tx.script_sig_prefix = coinbaseTx.vin[0].scriptSig;
    if (nHeight <= 16) {
        // For blocks at heights <= 16, the BIP34-encoded height alone is only
        // one byte. Consensus requires coinbase scriptSigs to be at least two
        // bytes long (bad-cb-length), so an OP_0 is always appended at those
        // heights.
        coinbaseTx.vin[0].scriptSig << OP_0;
    }
    Assert(nHeight > 0);
    coinbaseTx.nLockTime = static_cast<uint32_t>(nHeight - 1);
    coinbase_tx.lock_time = coinbaseTx.nLockTime;

    pblock->vtx[0] = MakeTransactionRef(std::move(coinbaseTx));
    m_chainstate.m_chainman.GenerateCoinbaseCommitment(*pblock, pindexPrev);

    const CTransactionRef& final_coinbase{pblock->vtx[0]};
    if (final_coinbase->HasWitness()) {
        const auto& witness_stack{final_coinbase->vin[0].scriptWitness.stack};
        // Consensus requires the coinbase witness stack to have exactly one
        // element of 32 bytes.
        Assert(witness_stack.size() == 1 && witness_stack[0].size() == 32);
        coinbase_tx.witness = uint256(witness_stack[0]);
    }
    if (dev_tax_output) coinbase_tx.required_outputs.push_back(final_coinbase->vout[1]);
    for (size_t i{0}; i < sidechain_messages.size(); ++i) {
        coinbase_tx.required_outputs.push_back(final_coinbase->vout[(dev_tax_output ? 2 : 1) + i]);
    }
    if (const int witness_index = GetWitnessCommitmentIndex(*pblock); witness_index != NO_WITNESS_COMMITMENT) {
        Assert(witness_index >= 0 && static_cast<size_t>(witness_index) < final_coinbase->vout.size());
        coinbase_tx.required_outputs.push_back(final_coinbase->vout[witness_index]);
    }

    LogDebug(BCLog::MINING, "CreateNewBlock(): block weight: %u txs: %u fees: %ld sigops %d\n", GetBlockWeight(*pblock), nBlockTx, nFees, nBlockSigOpsCost);

    // Fill in header
    pblock->hashPrevBlock  = pindexPrev->GetBlockHash();
    UpdateTime(pblock, chainparams.GetConsensus(), pindexPrev);
    pblock->nBits          = GetNextWorkRequired(pindexPrev, pblock, chainparams.GetConsensus());
    pblock->nNonce         = 0;

    if (m_options.test_block_validity) {
        if (BlockValidationState state{TestBlockValidity(m_chainstate, *pblock, /*check_pow=*/false, /*check_merkle_root=*/false)}; !state.IsValid()) {
            throw std::runtime_error(strprintf("TestBlockValidity failed: %s", state.ToString()));
        }
    }
    const auto time_2{SteadyClock::now()};

    LogDebug(BCLog::BENCH, "CreateNewBlock() chunks: %.2fms, validity: %.2fms (total %.2fms)\n",
             Ticks<MillisecondsDouble>(time_1 - time_start),
             Ticks<MillisecondsDouble>(time_2 - time_1),
             Ticks<MillisecondsDouble>(time_2 - time_start));

    return std::move(pblocktemplate);
}

void BlockAssembler::addDeposits()
{
    const Consensus::Params& consensus{chainparams.GetConsensus()};
    drivechain::ParentChainView* const parent{m_chainstate.m_chainman.m_options.parent_chain};
    if (!consensus.deposit_slot || !parent) return;

    try {
        parent->Update();
    } catch (const drivechain::DepositSourceError& e) {
        LogWarning("Building a block without deposits: %s", e.what());
        return;
    }
    const std::vector<drivechain::Deposit> deposits{parent->ConfirmedDeposits(drivechain::ReadDepositState(m_chainstate.CoinsTip()).next_sequence)};
    // In order, as many as fit
    for (const drivechain::Deposit& deposit : deposits) {
        CTransactionRef tx{drivechain::MakeDepositTransaction(deposit)};
        if (!TestChunkBlockLimits(GetTransactionWeight(*tx), GetLegacySigOpCount(*tx) * WITNESS_SCALE_FACTOR)) break;
        addParentChainEvent(std::move(tx));
    }
}

void BlockAssembler::addBundleOutcome()
{
    const Consensus::Params& consensus{chainparams.GetConsensus()};
    drivechain::ParentChainView* const parent{m_chainstate.m_chainman.m_options.parent_chain};
    if (!consensus.deposit_slot || !parent) return;

    const CCoinsViewCache& view{m_chainstate.CoinsTip()};
    const CTransactionRef pending{drivechain::PendingBlindedM6(view, drivechain::ReadWithdrawalState(view))};
    if (!pending) return;
    const uint256 m6id{pending->GetHash().ToUint256()};
    const auto outcome{parent->BundleOutcomeOf(m6id)};
    if (!outcome || !outcome->second) return;
    CTransactionRef tx{drivechain::MakeBundleOutcomeTransaction(m6id, outcome->first)};
    if (!TestChunkBlockLimits(GetTransactionWeight(*tx), GetLegacySigOpCount(*tx) * WITNESS_SCALE_FACTOR)) return;
    addParentChainEvent(std::move(tx));
}

void BlockAssembler::addSidechainPart()
{
    bip300::Producer* const producer{m_chainstate.m_chainman.m_options.sidechain_producer};
    if (!producer) return;
    const CCoinsViewCache& view{m_chainstate.CoinsTip()};
    const auto state{bip300::ReadState(view)};
    if (!state) {
        LogWarning("Building a block without sidechain messages: sidechain state corrupt");
        return;
    }
    // Leave room for the messages in the coinbase
    static constexpr int64_t MESSAGES_ROOM{4'000};
    const int64_t room{int64_t(*Assert(m_options.block_max_weight)) - int64_t(nBlockWeight) - MESSAGES_ROOM};
    bip300::Producer::BlockPart part{producer->MakeBlockPart(
        *state, nHeight, chainparams.GetConsensus().sidechains,
        [&view](uint8_t slot, const uint256& m6id) { return view.HaveCoin(bip300::ProposedBundleOutpoint(slot, m6id)); },
        std::max<int64_t>(0, room))};
    for (const CScript& message : part.messages) {
        nBlockWeight += ::GetSerializeSize(CTxOut{0, message}) * WITNESS_SCALE_FACTOR;
    }
    for (const CTransactionRef& payout : part.payouts) {
        nBlockWeight += GetTransactionWeight(*payout);
        nBlockSigOpsCost += GetLegacySigOpCount(*payout) * WITNESS_SCALE_FACTOR;
    }
    m_sidechain_messages = std::move(part.messages);
    m_payouts = std::move(part.payouts);
}

void BlockAssembler::chooseBmmRequests()
{
    const uint256 tip{m_chainstate.m_chain.Tip()->GetBlockHash()};
    std::map<uint8_t, std::pair<CAmount, Txid>> best;
    for (const CTxMemPoolEntryRef& entry : m_mempool->entryAll()) {
        const auto request{bip300::ParseBmmRequest(entry.get().GetTx())};
        if (!request || request->prev_block != tip || entry.get().GetTx().DifficultyFactor() > m_max_difficulty_factor) continue;
        const std::pair bid{entry.get().GetModifiedFee(), entry.get().GetTx().GetHash()};
        const auto [it, inserted]{best.emplace(request->slot, bid)};
        if (!inserted && bid.first > it->second.first) it->second = bid;
    }
    for (const auto& [slot, bid] : best) {
        m_bmm_requests.emplace(slot, bid.second);
        // Room for its M7
        nBlockWeight += ::GetSerializeSize(CTxOut{0, bip300::MakeCoinbaseMessageScript(bip300::BmmAccept{slot, uint256{}})}) * WITNESS_SCALE_FACTOR;
    }
}

void BlockAssembler::addMempoolTxs()
{
    // The block's transactions decide how hard its proof of work is: try each
    // difficulty factor the mempool has, and keep the one earning the most
    // per work.  The block so far (events, payouts' room) is the same for all.
    std::set<int> factors{1};
    for (const CTxMemPoolEntryRef& entry : m_mempool->entryAll()) factors.insert(entry.get().GetTx().DifficultyFactor());
    CAmount payout_fees{0};
    for (const CTransactionRef& payout : m_payouts) payout_fees += bip300::ParseM6Fee(*payout).value_or(0);

    CBlockTemplate& tmpl{*pblocktemplate};
    const auto weight{nBlockWeight}, sigops{nBlockSigOpsCost}, txs{nBlockTx};
    const CAmount fees{nFees};
    const size_t vtx{tmpl.block.vtx.size()}, feerates{tmpl.m_package_feerates.size()};
    const auto restore{[&] {
        nBlockWeight = weight;
        nBlockSigOpsCost = sigops;
        nBlockTx = txs;
        nFees = fees;
        tmpl.block.vtx.resize(vtx);
        tmpl.vTxFees.resize(vtx - 1);
        tmpl.vTxSigOpsCost.resize(vtx - 1);
        tmpl.m_package_feerates.resize(feerates);
        m_bmm_requests.clear();
    }};
    const auto fill{[&](int factor) EXCLUSIVE_LOCKS_REQUIRED(::cs_main, m_mempool->cs) {
        m_max_difficulty_factor = factor;
        chooseBmmRequests();
        m_mempool->StartBlockBuilding();
        addChunks();
        m_mempool->StopBlockBuilding();
    }};

    int best{1};
    CAmount best_fees{-1};
    if (factors.size() > 1) {
        for (const int factor : factors) {
            fill(factor);
            const CAmount block_fees{nFees + payout_fees};
            // block_fees / factor > best_fees / best, ties to the lower factor
            if (best_fees < 0 || arith_uint256(uint64_t(block_fees)) * arith_uint256(uint64_t(best)) > arith_uint256(uint64_t(best_fees)) * arith_uint256(uint64_t(factor))) {
                best = factor;
                best_fees = block_fees;
            }
            restore();
        }
    }
    fill(best);
}

void BlockAssembler::addPayouts()
{
    // Their room was reserved by addSidechainPart
    for (CTransactionRef& payout : m_payouts) {
        const CAmount fee{*Assert(bip300::ParseM6Fee(*payout))};
        pblocktemplate->block.vtx.push_back(std::move(payout));
        pblocktemplate->vTxFees.push_back(fee);
        pblocktemplate->vTxSigOpsCost.push_back(GetLegacySigOpCount(*pblocktemplate->block.vtx.back()) * WITNESS_SCALE_FACTOR);
        nFees += fee;
        ++nBlockTx;
    }
    m_payouts.clear();
}

void BlockAssembler::addParentChainEvent(CTransactionRef tx)
{
    const int64_t weight{GetTransactionWeight(*tx)};
    const int64_t sigops_cost{GetLegacySigOpCount(*tx) * WITNESS_SCALE_FACTOR};
    pblocktemplate->block.vtx.push_back(std::move(tx));
    pblocktemplate->vTxFees.push_back(0);
    pblocktemplate->vTxSigOpsCost.push_back(sigops_cost);
    nBlockWeight += weight;
    nBlockSigOpsCost += sigops_cost;
    ++nBlockTx;
}

bool BlockAssembler::TestChunkBlockLimits(int64_t chunk_weight, int64_t chunk_sigops_cost) const
{
    // block_max_weight has been flattened before block assembly limit checks.
    Assert(m_options.block_max_weight);
    if (nBlockWeight + chunk_weight >= m_options.block_max_weight) {
        return false;
    }
    if (nBlockSigOpsCost + chunk_sigops_cost >= static_cast<uint64_t>(chainparams.GetConsensus().nMaxBlockSigOpsCost)) {
        return false;
    }
    return true;
}

// Perform transaction-level checks before adding to block:
// - transaction finality (locktime)
bool BlockAssembler::TestChunkTransactions(const std::vector<CTxMemPoolEntryRef>& txs) const
{
    for (const auto tx : txs) {
        if (!IsFinalTx(tx.get().GetTx(), nHeight, m_lock_time_cutoff)) {
            return false;
        }
        if (tx.get().GetTx().DifficultyFactor() > m_max_difficulty_factor) return false;
        // Only the BMM request chosen for its slot
        if (const auto request{bip300::ParseBmmRequest(tx.get().GetTx())}) {
            const auto chosen{m_bmm_requests.find(request->slot)};
            if (chosen == m_bmm_requests.end() || chosen->second != tx.get().GetTx().GetHash()) return false;
        }
    }
    return true;
}

void BlockAssembler::AddToBlock(const CTxMemPoolEntry& entry)
{
    pblocktemplate->block.vtx.emplace_back(entry.GetSharedTx());
    pblocktemplate->vTxFees.push_back(entry.GetFee());
    pblocktemplate->vTxSigOpsCost.push_back(entry.GetSigOpCost());
    nBlockWeight += entry.GetTxWeight();
    ++nBlockTx;
    nBlockSigOpsCost += entry.GetSigOpCost();
    nFees += entry.GetFee();

    if (*m_options.print_modified_fee) {
        LogInfo("fee rate %s txid %s\n",
                  CFeeRate(entry.GetModifiedFee(), entry.GetTxSize()).ToString(),
                  entry.GetTx().GetHash().ToString());
    }
}

void BlockAssembler::addChunks()
{
    // Limit the number of attempts to add transactions to the block when it is
    // close to full; this is just a simple heuristic to finish quickly if the
    // mempool has a lot of entries.
    const int64_t MAX_CONSECUTIVE_FAILURES = 1000;
    constexpr int32_t BLOCK_FULL_ENOUGH_WEIGHT_DELTA = 4000;
    int64_t nConsecutiveFailed = 0;

    std::vector<CTxMemPoolEntry::CTxMemPoolEntryRef> selected_transactions;
    selected_transactions.reserve(MAX_CLUSTER_COUNT_LIMIT);
    FeePerWeight chunk_feerate;

    // This fills selected_transactions
    chunk_feerate = m_mempool->GetBlockBuilderChunk(selected_transactions);
    FeePerVSize chunk_feerate_vsize = ToFeePerVSize(chunk_feerate);

    while (selected_transactions.size() > 0) {
        // Check to see if min fee rate is still respected.
        if (ByRatio{chunk_feerate_vsize} < ByRatio{m_options.block_min_fee_rate->GetFeePerVSize()}) {
            // Everything else we might consider has a lower feerate
            return;
        }

        int64_t chunk_sig_ops = 0;
        int64_t chunk_weight = 0;
        for (const auto& tx : selected_transactions) {
            chunk_sig_ops += tx.get().GetSigOpCost();
            chunk_weight += tx.get().GetTxWeight();
        }

        // Check to see if this chunk will fit.
        if (!TestChunkBlockLimits(chunk_weight, chunk_sig_ops) || !TestChunkTransactions(selected_transactions)) {
            // This chunk won't fit, so we skip it and will try the next best one.
            m_mempool->SkipBuilderChunk();
            ++nConsecutiveFailed;

            // block_max_weight has been flattened before block assembly limit checks.
            Assert(m_options.block_max_weight);
            if (nConsecutiveFailed > MAX_CONSECUTIVE_FAILURES && nBlockWeight +
                    BLOCK_FULL_ENOUGH_WEIGHT_DELTA > *m_options.block_max_weight) {
                // Give up if we're close to full and haven't succeeded in a while
                return;
            }
        } else {
            m_mempool->IncludeBuilderChunk();

            // This chunk will fit, so add it to the block.
            nConsecutiveFailed = 0;
            for (const auto& tx : selected_transactions) {
                AddToBlock(tx);
            }
            pblocktemplate->m_package_feerates.emplace_back(chunk_feerate_vsize);
        }

        selected_transactions.clear();
        chunk_feerate = m_mempool->GetBlockBuilderChunk(selected_transactions);
        chunk_feerate_vsize = ToFeePerVSize(chunk_feerate);
    }
}

void AddMerkleRootAndCoinbase(CBlock& block, CTransactionRef coinbase, uint32_t version, uint32_t timestamp, uint32_t nonce)
{
    if (block.vtx.size() == 0) {
        block.vtx.emplace_back(coinbase);
    } else {
        block.vtx[0] = coinbase;
    }
    block.nVersion = version;
    block.nTime = timestamp;
    block.nNonce = nonce;
    block.hashMerkleRoot = BlockMerkleRoot(block);

    // Reset cached checks
    block.m_checked_witness_commitment = false;
    block.m_checked_merkle_root = false;
    block.fChecked = false;
}

namespace {
class SubmitBlockStateCatcher final : public CValidationInterface
{
public:
    uint256 m_hash;
    bool m_found{false};
    BlockValidationState m_state;

    explicit SubmitBlockStateCatcher(const uint256& hash) : m_hash{hash} {}

protected:
    void BlockChecked(const std::shared_ptr<const CBlock>& block, const BlockValidationState& state) override
    {
        if (block->GetHash() != m_hash) return;
        // ProcessNewBlock emits BlockChecked synchronously while holding cs_main,
        // so SubmitBlock can read these fields after ProcessNewBlock returns
        // without extra synchronization.
        m_found = true;
        m_state = state;
    }
};
} // namespace

bool SubmitBlock(ChainstateManager& chainman, const std::shared_ptr<const CBlock>& block, std::string& reason, std::string& debug)
{
    reason.clear();
    debug.clear();

    // This follows the submitblock RPC's validation-state capture pattern, but
    // is intentionally kept separate from the RPC implementation. The RPC entry
    // point decodes hex, formats BIP22/JSONRPC results, and calls
    // UpdateUncommittedBlockStructures() for legacy witness handling. IPC
    // callers submit already-formed blocks and need bool + reason/debug
    // results.
    auto sc = std::make_shared<SubmitBlockStateCatcher>(block->GetHash());
    CHECK_NONFATAL(chainman.m_options.signals)->RegisterSharedValidationInterface(sc);
    bool new_block;
    bool accepted = chainman.ProcessNewBlock(block, /*force_processing=*/true, /*min_pow_checked=*/true, /*new_block=*/&new_block);
    // No queue drain is needed. The BlockChecked notification used above is
    // emitted synchronously by ProcessNewBlock, unlike most validation signals.
    CHECK_NONFATAL(chainman.m_options.signals)->UnregisterSharedValidationInterface(sc);

    if (!new_block && accepted) {
        reason = "duplicate";
    } else if (!accepted && (!sc->m_found || sc->m_state.IsValid())) {
        // ProcessNewBlock can fail without a validation result, for example
        // from an activation or system error. It can also fail after a valid
        // BlockChecked result. In these cases the validation result is
        // inconclusive.
        reason = "inconclusive";
    } else if (!sc->m_found) {
        // The block was accepted but not connected, for example if it does not
        // have more work than the current tip.
        reason = "inconclusive";
    } else if (!sc->m_state.IsValid()) {
        reason = sc->m_state.GetRejectReason();
        debug = sc->m_state.GetDebugMessage();
    }
    const bool result{accepted && new_block && reason.empty()};
    CHECK_NONFATAL(result == reason.empty());
    return result;
}

void InterruptWait(KernelNotifications& kernel_notifications, bool& interrupt_wait)
{
    LOCK(kernel_notifications.m_tip_block_mutex);
    interrupt_wait = true;
    kernel_notifications.m_tip_block_cv.notify_all();
}

std::unique_ptr<CBlockTemplate> WaitAndCreateNewBlock(ChainstateManager& chainman,
                                                      KernelNotifications& kernel_notifications,
                                                      CTxMemPool* mempool,
                                                      const std::unique_ptr<CBlockTemplate>& block_template,
                                                      const BlockWaitOptions& wait_options,
                                                      const BlockCreateOptions& create_options,
                                                      bool& interrupt_wait)
{
    // Delay calculating the current template fees, just in case a new block
    // comes in before the next tick.
    CAmount current_fees = -1;

    // Alternate waiting for a new tip and checking if fees have risen.
    // The latter check is expensive so we only run it once per second.
    auto now{NodeClock::now()};
    const auto deadline = now + wait_options.timeout;
    const MillisecondsDouble tick{1000};
    const bool allow_min_difficulty{chainman.GetParams().GetConsensus().fPowAllowMinDifficultyBlocks};

    do {
        bool tip_changed{false};
        {
            WAIT_LOCK(kernel_notifications.m_tip_block_mutex, lock);
            // Note that wait_until() checks the predicate before waiting
            kernel_notifications.m_tip_block_cv.wait_until(lock, std::min(now + tick, deadline), [&]() EXCLUSIVE_LOCKS_REQUIRED(kernel_notifications.m_tip_block_mutex) {
                AssertLockHeld(kernel_notifications.m_tip_block_mutex);
                const auto tip_block{kernel_notifications.TipBlock()};
                // We assume tip_block is set, because this is an instance
                // method on BlockTemplate and no template could have been
                // generated before a tip exists.
                tip_changed = Assume(tip_block) && tip_block != block_template->block.hashPrevBlock;
                return tip_changed || chainman.m_interrupt || interrupt_wait;
            });
            if (interrupt_wait) {
                interrupt_wait = false;
                return nullptr;
            }
        }

        if (chainman.m_interrupt) return nullptr;
        // At this point the tip changed, a full tick went by or we reached
        // the deadline.

        // Must release m_tip_block_mutex before locking cs_main, to avoid deadlocks.
        LOCK(::cs_main);

        // On test networks return a minimum difficulty block after 20 minutes
        if (!tip_changed && allow_min_difficulty) {
            const NodeClock::time_point tip_time{std::chrono::seconds{chainman.ActiveChain().Tip()->GetBlockTime()}};
            if (now > tip_time + 20min) {
                tip_changed = true;
            }
        }

        /**
         * We determine if fees increased compared to the previous template by generating
         * a fresh template. There may be more efficient ways to determine how much
         * (approximate) fees for the next block increased, perhaps more so after
         * Cluster Mempool.
         *
         * We'll also create a new template if the tip changed during this iteration.
         */
        if (wait_options.fee_threshold < MAX_MONEY || tip_changed) {
            auto new_tmpl{BlockAssembler{
                chainman.ActiveChainstate(),
                mempool,
                create_options
                }.CreateNewBlock()};

            // If the tip changed, return the new template regardless of its fees.
            if (tip_changed) return new_tmpl;

            // Calculate the original template total fees if we haven't already
            if (current_fees == -1) {
                current_fees = std::accumulate(block_template->vTxFees.begin(), block_template->vTxFees.end(), CAmount{0});
            }

            // Check if fees increased enough to return the new template
            const CAmount new_fees = std::accumulate(new_tmpl->vTxFees.begin(), new_tmpl->vTxFees.end(), CAmount{0});
            Assume(wait_options.fee_threshold != MAX_MONEY);
            if (new_fees >= current_fees + wait_options.fee_threshold) return new_tmpl;
        }

        now = NodeClock::now();
    } while (now < deadline);

    return nullptr;
}

std::optional<BlockRef> GetTip(ChainstateManager& chainman)
{
    LOCK(::cs_main);
    CBlockIndex* tip{chainman.ActiveChain().Tip()};
    if (!tip) return {};
    return BlockRef{tip->GetBlockHash(), tip->nHeight};
}

bool CooldownIfHeadersAhead(ChainstateManager& chainman, KernelNotifications& kernel_notifications, const BlockRef& last_tip, bool& interrupt_mining)
{
    uint256 last_tip_hash{last_tip.hash};

    while (const std::optional<int> remaining = chainman.BlocksAheadOfTip()) {
        const int cooldown_seconds = std::clamp(*remaining, 3, 20);
        const auto cooldown_deadline{MockableSteadyClock::now() + std::chrono::seconds{cooldown_seconds}};

        {
            WAIT_LOCK(kernel_notifications.m_tip_block_mutex, lock);
            kernel_notifications.m_tip_block_cv.wait_until(lock, cooldown_deadline, [&]() EXCLUSIVE_LOCKS_REQUIRED(kernel_notifications.m_tip_block_mutex) {
                const auto tip_block = kernel_notifications.TipBlock();
                return chainman.m_interrupt || interrupt_mining || (tip_block && *tip_block != last_tip_hash);
            });
            if (chainman.m_interrupt || interrupt_mining) {
                interrupt_mining = false;
                return false;
            }

            // If the tip changed during the wait, extend the deadline
            const auto tip_block = kernel_notifications.TipBlock();
            if (tip_block && *tip_block != last_tip_hash) {
                last_tip_hash = *tip_block;
                continue;
            }
        }

        // No tip change and the cooldown window has expired.
        if (MockableSteadyClock::now() >= cooldown_deadline) break;
    }

    return true;
}

std::optional<BlockRef> WaitTipChanged(ChainstateManager& chainman, KernelNotifications& kernel_notifications, const uint256& current_tip, MillisecondsDouble& timeout, bool& interrupt)
{
    Assume(timeout >= 0ms); // No internal callers should use a negative timeout
    if (timeout < 0ms) timeout = 0ms;
    if (timeout > std::chrono::years{100}) timeout = std::chrono::years{100}; // Upper bound to avoid UB in std::chrono
    auto deadline{std::chrono::steady_clock::now() + timeout};
    {
        WAIT_LOCK(kernel_notifications.m_tip_block_mutex, lock);
        // For callers convenience, wait longer than the provided timeout
        // during startup for the tip to be non-null. That way this function
        // always returns valid tip information when possible and only
        // returns null when shutting down, not when timing out.
        kernel_notifications.m_tip_block_cv.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(kernel_notifications.m_tip_block_mutex) {
            return kernel_notifications.TipBlock() || chainman.m_interrupt || interrupt;
        });
        if (chainman.m_interrupt || interrupt) {
            interrupt = false;
            return {};
        }
        // At this point TipBlock is set, so continue to wait until it is
        // different then `current_tip` provided by caller.
        kernel_notifications.m_tip_block_cv.wait_until(lock, deadline, [&]() EXCLUSIVE_LOCKS_REQUIRED(kernel_notifications.m_tip_block_mutex) {
            return Assume(kernel_notifications.TipBlock()) != current_tip || chainman.m_interrupt || interrupt;
        });
        if (chainman.m_interrupt || interrupt) {
            interrupt = false;
            return {};
        }
    }

    // Must release m_tip_block_mutex before getTip() locks cs_main, to
    // avoid deadlocks.
    return GetTip(chainman);
}

} // namespace node
