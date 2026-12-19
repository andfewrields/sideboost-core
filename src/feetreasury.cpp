// Copyright (c) 2026 The SideBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <feetreasury.h>

#include <bip300/state.h>
#include <coins.h>
#include <hash.h>

#include <string>

namespace feetreasury {

COutPoint FeeTreasuryOutpoint()
{
    static const Txid txid{Txid::FromUint256((HashWriter{} << std::string{"SideBoost fee treasury"}).GetSHA256())};
    return COutPoint{txid, 0};
}

std::optional<CAmount> Read(const CCoinsViewCache& view)
{
    const Coin& coin{view.AccessCoin(FeeTreasuryOutpoint())};
    if (coin.IsSpent()) return 0;
    const auto data{bip300::ParseDataCoin(coin)};
    if (!data || !data->empty() || coin.out.nValue <= 0 || !MoneyRange(coin.out.nValue)) return std::nullopt;
    return coin.out.nValue;
}

void Write(CCoinsViewCache& view, CAmount before, CAmount after, int height, std::vector<StateCoinChange>& changes)
{
    if (before == after) return;
    bip300::ChangeCoin(view, FeeTreasuryOutpoint(), after == 0 ? Coin{} : bip300::MakeDataCoin({}, after, height), changes);
}

} // namespace feetreasury
