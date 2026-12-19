#!/usr/bin/env python3
# Copyright (c) 2026 The SideBoost developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the fee treasury (feetreasury.h).

A block's fees all go to the fee treasury, and the block may claim a quarter
of it, rounded up, besides the subsidy (regtest's only).  What the coinbase
doesn't claim of it stays in the treasury; an unclaimed subsidy is lost.
"""

from decimal import Decimal

from test_framework.blocktools import REGTEST_RETARGET_PERIOD, create_block, create_coinbase
from test_framework.messages import BLOCK_SPACING, COIN, CTxOut
from test_framework.script import CScript, OP_TRUE
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal
from test_framework.wallet import MiniWallet


def payout(treasury):
    return (treasury + 3) // 4


def subsidy(height):
    return (50 * COIN) >> (height // REGTEST_RETARGET_PERIOD)


class FeeTreasuryTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.extra_args = [["-coinstatsindex"]]

    def treasury(self):
        return round(self.nodes[0].getblockchaininfo()["fee_treasury"] * COIN)

    def coinbase_value(self, blockhash):
        return sum(round(out["value"] * COIN) for out in self.nodes[0].getblock(blockhash, 2)["tx"][0]["vout"])

    def unclaimed(self, blockhash):
        self.wait_until(lambda: self.nodes[0].getindexinfo()["coinstatsindex"]["synced"])
        return round(self.nodes[0].gettxoutsetinfo("muhash", blockhash)["block_info"]["unspendables"]["unclaimed_rewards"] * COIN)

    def generate_one(self, generator):
        """Mine a block, one block interval of mock time after the tip, so
        timestamps stay within the max future block time."""
        node = self.nodes[0]
        self.mocktime = max(self.mocktime, node.getblockheader(node.getbestblockhash())["time"]) + BLOCK_SPACING
        node.setmocktime(self.mocktime)
        return self.generate(generator, 1)[0]

    def submit(self, value):
        """Submit an empty block on the tip whose coinbase pays `value`."""
        node = self.nodes[0]
        height = node.getblockcount() + 1
        coinbase = create_coinbase(height)
        coinbase.vout = [CTxOut(value, CScript([OP_TRUE]))]
        tip = node.getbestblockhash()
        block = create_block(int(tip, 16), coinbase, ntime=node.getblockheader(tip)["time"] + 1)
        block.solve()
        return node.submitblock(block.serialize().hex()), block.hash_hex

    def run_test(self):
        node = self.nodes[0]
        wallet = MiniWallet(node)
        self.mocktime = node.getblockheader(node.getbestblockhash())["time"]

        self.log.info("The treasury starts empty, and blocks without fees claim only the subsidy")
        assert_equal(self.treasury(), 0)
        tip = self.generate_one(wallet)
        assert_equal(self.coinbase_value(tip), subsidy(node.getblockcount()))
        assert_equal(self.treasury(), 0)

        self.log.info("A block's fees go to the treasury, which pays it a quarter, rounded up")
        # Not a multiple of 4, to test the rounding
        fee = round(wallet.send_self_transfer(from_node=node, fee=Decimal("0.00100001"))["fee"] * COIN)
        assert_equal(fee, 100_001)
        template = node.getblocktemplate({"rules": ["segwit"]})
        assert_equal(template["coinbasevalue"], subsidy(node.getblockcount() + 1) + payout(fee))
        tip = self.generate_one(node)
        assert_equal(self.coinbase_value(tip), subsidy(node.getblockcount()) + payout(fee))
        assert_equal(self.treasury(), fee - payout(fee))
        assert_equal(self.unclaimed(tip), 0)

        self.log.info("Blocks without fees claim a quarter of what is left")
        for _ in range(3):
            treasury = self.treasury()
            tip = self.generate_one(wallet)
            assert_equal(self.coinbase_value(tip), subsidy(node.getblockcount()) + payout(treasury))
            assert_equal(self.treasury(), treasury - payout(treasury))

        self.log.info("A coinbase may not claim more")
        treasury = self.treasury()
        reward = subsidy(node.getblockcount() + 1) + payout(treasury)
        assert_equal(self.submit(reward + 1)[0], "bad-cb-amount")
        assert_equal(self.treasury(), treasury)

        self.log.info("What a coinbase leaves of the payout stays in the treasury")
        result, block = self.submit(reward - 10)
        assert_equal(result, None)
        assert_equal(node.getbestblockhash(), block)
        assert_equal(self.treasury(), treasury - payout(treasury) + 10)
        assert_equal(self.unclaimed(block), 0)

        self.log.info("An unclaimed subsidy is lost")
        treasury = self.treasury()
        result, block = self.submit(subsidy(node.getblockcount() + 1) - 7)
        assert_equal(result, None)
        assert_equal(self.treasury(), treasury)
        assert_equal(self.unclaimed(block), 7)

        self.log.info("Disconnecting blocks restores the treasury")
        before = self.treasury()
        fee = round(wallet.send_self_transfer(from_node=node, fee=Decimal("0.00200003"))["fee"] * COIN)
        tip = self.generate_one(node)
        assert_equal(self.treasury(), before + fee - payout(before + fee))
        node.invalidateblock(tip)
        assert_equal(self.treasury(), before)
        node.reconsiderblock(tip)
        assert_equal(node.getbestblockhash(), tip)
        after = self.treasury()
        assert_equal(after, before + fee - payout(before + fee))

        self.log.info("The treasury is kept across restarts, and in the UTXO set hash")
        utxo_hash = node.gettxoutsetinfo()["hash_serialized_3"]
        self.restart_node(0)
        assert_equal(self.treasury(), after)
        assert_equal(node.gettxoutsetinfo()["hash_serialized_3"], utxo_hash)
        assert_equal(node.gettxoutsetinfo("muhash")["muhash"], node.gettxoutsetinfo("muhash", use_index=False)["muhash"])

        self.log.info("Blocks without fees empty it, down to a last satoshi")
        self.mocktime = node.getblockheader(node.getbestblockhash())["time"]
        while self.treasury() > 1:
            self.generate_one(wallet)
        tip = self.generate_one(wallet)
        assert_equal(self.coinbase_value(tip), subsidy(node.getblockcount()) + 1)
        assert_equal(self.treasury(), 0)
        tip = self.generate_one(wallet)
        assert_equal(self.coinbase_value(tip), subsidy(node.getblockcount()))
        assert_equal(node.gettxoutsetinfo("muhash")["muhash"], node.gettxoutsetinfo("muhash", use_index=False)["muhash"])


if __name__ == '__main__':
    FeeTreasuryTest(__file__).main()
