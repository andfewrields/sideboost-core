// Copyright (c) 2026 The SideBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <bip300/state.h>
#include <chainparams.h>
#include <coins.h>
#include <feetreasury.h>
#include <script/script.h>
#include <test/util/setup_common.h>
#include <util/chaintype.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

BOOST_FIXTURE_TEST_SUITE(feetreasury_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(payout)
{
    // A quarter, rounded up
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(0), 0);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(1), 1);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(3), 1);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(4), 1);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(5), 2);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(4'001), 1'001);
    BOOST_CHECK_EQUAL(feetreasury::GetPayout(MAX_MONEY), MAX_MONEY / 4);
}

BOOST_AUTO_TEST_CASE(read_write)
{
    CCoinsViewCache view{&CoinsViewEmpty::Get()};
    std::vector<StateCoinChange> changes;

    // Empty: no coin
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 0);
    feetreasury::Write(view, 0, 0, 1, changes);
    BOOST_CHECK(changes.empty());

    // A coin holding it, which no input can spend
    feetreasury::Write(view, 0, 1'234, 1, changes);
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 1'234);
    const Coin& coin{view.AccessCoin(feetreasury::FeeTreasuryOutpoint())};
    BOOST_CHECK_EQUAL(coin.out.nValue, 1'234);
    BOOST_CHECK_EQUAL(coin.nHeight, 1U);
    BOOST_CHECK(!coin.IsCoinBase());
    BOOST_CHECK(coin.out.scriptPubKey == (CScript() << OP_0 << OP_DROP << OP_FALSE));
    feetreasury::Write(view, 1'234, 1'000, 2, changes);
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 1'000);

    // Emptied, it has none
    feetreasury::Write(view, 1'000, 0, 3, changes);
    BOOST_CHECK(!view.HaveCoin(feetreasury::FeeTreasuryOutpoint()));
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 0);

    // Each change is undone
    BOOST_REQUIRE_EQUAL(changes.size(), 3U);
    BOOST_CHECK(bip300::UndoStateChanges(view, {changes[2]}));
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 1'000);
    BOOST_CHECK(bip300::UndoStateChanges(view, {changes[0], changes[1]}));
    BOOST_CHECK_EQUAL(*feetreasury::Read(view), 0);

    // A corrupt coin
    view.AddCoin(feetreasury::FeeTreasuryOutpoint(), Coin{CTxOut{5, CScript() << OP_TRUE}, 1, false}, false);
    BOOST_CHECK(!feetreasury::Read(view));
    view.SpendCoin(feetreasury::FeeTreasuryOutpoint());
    view.AddCoin(feetreasury::FeeTreasuryOutpoint(), bip300::MakeDataCoin({}, 0, 1), false);
    BOOST_CHECK(!feetreasury::Read(view));
}

BOOST_AUTO_TEST_CASE(block_reward)
{
    const auto params{CreateChainParams(*m_node.args, ChainType::MAIN)};
    const Consensus::Params& consensus{params->GetConsensus()};
    BOOST_REQUIRE_EQUAL(GetBlockSubsidy(1, consensus), 0);
    CCoinsViewCache view{&CoinsViewEmpty::Get()};
    std::vector<StateCoinChange> changes;

    // Fees go to the treasury first
    BOOST_CHECK_EQUAL(*GetBlockReward(view, 1, 0, consensus), 0);
    BOOST_CHECK_EQUAL(*GetBlockReward(view, 1, 1, consensus), 1);
    BOOST_CHECK_EQUAL(*GetBlockReward(view, 1, 10, consensus), 3);
    feetreasury::Write(view, 0, 30, 1, changes);
    BOOST_CHECK_EQUAL(*GetBlockReward(view, 2, 0, consensus), 8);
    BOOST_CHECK_EQUAL(*GetBlockReward(view, 2, 10, consensus), 10);
}

BOOST_AUTO_TEST_SUITE_END()
