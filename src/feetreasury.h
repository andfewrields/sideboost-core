// Copyright (c) 2026 The SideBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_FEETREASURY_H
#define BITCOIN_FEETREASURY_H

#include <consensus/amount.h>
#include <primitives/transaction.h>
#include <undo.h>

#include <optional>
#include <vector>

class CCoinsViewCache;

/**
 * The fee treasury.  With no block subsidy, it keeps miners' rewards
 * steadier than the fees of each block would.
 *
 * A block's fees all go to the treasury; the block may then claim a quarter
 * of it, rounded up (GetPayout()), as the reward that the dev tax and the
 * miner share.  What the coinbase doesn't claim of it stays in the treasury.
 * A block subsidy (regtest's only) is paid besides, not through it.
 *
 * The UTXO set holds it, in a state coin (bip300/state.h) no transaction
 * creates or spends, at FeeTreasuryOutpoint(); there is none while the
 * treasury is empty.  A block's change to it is the last in its undo data
 * (CBlockUndo::vstate), so flushing, assumeutxo, the UTXO set hash and the
 * coin stats cover it.
 */
namespace feetreasury {

/** A block may claim 1 / PAYOUT_DIVISOR of the treasury, rounded up.  */
static constexpr CAmount PAYOUT_DIVISOR{4};

/** What a block may claim of `treasury`, its own fees included.  */
constexpr CAmount GetPayout(CAmount treasury)
{
    return (treasury + PAYOUT_DIVISOR - 1) / PAYOUT_DIVISOR;
}

static_assert(GetPayout(0) == 0);
static_assert(GetPayout(1) == 1);
static_assert(GetPayout(4) == 1);
static_assert(GetPayout(5) == 2);
static_assert(GetPayout(1'000) == 250);
static_assert(GetPayout(MAX_MONEY) == MAX_MONEY / 4);

/** Where the UTXO set holds the treasury.  */
COutPoint FeeTreasuryOutpoint();

/** The treasury `view` holds, or nullopt if its coin is corrupt.  */
std::optional<CAmount> Read(const CCoinsViewCache& view);

/** Change the treasury `view` holds from `before` to `after`, at block
 *  `height`, recording the change in `changes`.  */
void Write(CCoinsViewCache& view, CAmount before, CAmount after, int height, std::vector<StateCoinChange>& changes);

} // namespace feetreasury

#endif // BITCOIN_FEETREASURY_H
