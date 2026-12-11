#!/usr/bin/env python3
"""Hand-computed expected economics for every engine-demo scenario.

Purpose
    The acceptance checks in `run_demo.py` compare a live run's final projection and
    export against the numbers in this file. Every number is derived here, by plain
    exact arithmetic (`fractions.Fraction`), from the demo bundle's scenario prices and
    quantities (`make_bundles.py`) and the catalog contract terms copied below. Nothing
    is read from engine output, so a wrong engine computation cannot make its own
    expectation.

Catalog terms used (copied from scenarios/catalog-contract-v2/publisher/foundation and
cross-checked against those files by tests/acceptance/test_demo_bundles.py)
    * Fee policy 1 (every demo instrument): cumulative, 1 USD per native contract,
      minimum 0, posting scale 2, NEAREST_TIES_EVEN.
    * Futures cash policy FEES_ONLY_NO_SETTLEMENT_V1: cash moves only by fees.
    * Initial futures cash 1,000,000 USD; account gross cap 1,000,000 USD; margin cap
      250,000 USD.
    * Margin per lot (admission.margin): CL 5,000; ES 10,000; MES 1,000; NES 100 USD.
    * Reference gross per lot = anchor x multiplier x quantity step: CL 70 x 1000 =
      70,000; ES 7000 x 50 = 350,000; MES 7000 x 5 = 35,000; NES 7000 x 1/2 = 3,500 USD.
    * Price scale 2 (order limits are integer hundredths); money is an integer
      coefficient at 10^-8 (core/src/config.cpp parses money amounts at scale 8).
    * Exposure: CL/ES/MES/NES lots in their own basis; basis 201 LAB:SP500:NANO counts
      ES/MES/NES as 100/10/1 atoms.

Schedule arithmetic (master spec / execution/src/ports.cpp contract, restated)
    TWAP cumulative entitlement after k of n bins = floor(E k / n) (k = n is exactly E);
    static VWAP cumulative = floor(E * sum(w[0..k)) / sum(w)). Releases are the
    successive differences.
"""
from fractions import Fraction
from math import floor

MONEY_SCALE = 10 ** 8
PRICE_SCALE = 100

CL_M01 = '01000000000000000100000000000000'
CL_M02 = '01000000000000000200000000000000'
CL_M03 = '01000000000000000300000000000000'
ES = '01000000000000001b00000000000000'
MES = '01000000000000001c00000000000000'
NES = '01000000000000001d00000000000000'

INITIAL_CASH = Fraction(1_000_000)
FEE_PER_CONTRACT = Fraction(1)          # fee policy 1, USD per native contract
FEE_POSTING_SCALE = 2
MARGIN = {CL_M01: 5000, CL_M02: 5000, CL_M03: 5000, ES: 10000, MES: 1000, NES: 100}
REFERENCE_GROSS = {CL_M01: Fraction(70 * 1000), CL_M02: Fraction(70 * 1000),
                   CL_M03: Fraction(70 * 1000), ES: Fraction(7000 * 50),
                   MES: Fraction(7000 * 5), NES: Fraction(7000, 2)}
NANO_ATOMS = {ES: 100, MES: 10, NES: 1}
GROSS_CAP = Fraction(1_000_000)
MARGIN_CAP = Fraction(250_000)


def round_half_even(value, scale):
    """Round an exact Fraction to `scale` decimals, ties to even (fee posting rule)."""
    step = Fraction(1, 10 ** scale)
    units = value / step
    low = floor(units)
    rest = units - low
    if rest > Fraction(1, 2) or (rest == Fraction(1, 2) and low % 2 == 1):
        low += 1
    return low * step


def child_fee(contracts):
    """Cumulative fee-policy-1 charge of one child after `contracts` filled lots."""
    return round_half_even(FEE_PER_CONTRACT * contracts, FEE_POSTING_SCALE)


def money(usd):
    """Exact USD amount -> the engine's integer money coefficient (10^-8)."""
    value = Fraction(usd) * MONEY_SCALE
    assert value.denominator == 1, usd
    return int(value)


def price(text):
    """Decimal price text -> integer order-limit coefficient at scale 2."""
    value = Fraction(text) * PRICE_SCALE
    assert value.denominator == 1, text
    return int(value)


def twap_releases(target, bins):
    """Per-bin TWAP releases: differences of floor(E k / n), last bin exact."""
    cumulative = [floor(Fraction(target * k, bins)) for k in range(1, bins)] + [target]
    return [b - a for a, b in zip([0] + cumulative[:-1], cumulative)]


def vwap_releases(target, weights):
    """Per-bin static-VWAP releases: differences of floor(E * prefix / total)."""
    total = sum(weights)
    cumulative = [floor(Fraction(target * sum(weights[:k]), total))
                  for k in range(1, len(weights))] + [target]
    return [b - a for a, b in zip([0] + cumulative[:-1], cumulative)]


def account(fills):
    """Expected wallet after `fills` = [(instrument, lots, price_text), ...], one child each.

    Returns positions, fees, cash, held margin and reference gross in exact USD, plus the
    notional actually paid (informational: futures settle no principal in this policy).
    """
    positions, fees, notional = {}, Fraction(0), Fraction(0)
    for instrument, lots, text in fills:
        positions[instrument] = positions.get(instrument, 0) + lots
        fees += child_fee(lots)
        multiplier = REFERENCE_GROSS[instrument] / (7000 if instrument in NANO_ATOMS else 70)
        notional += Fraction(text) * multiplier * lots
    margin = sum(MARGIN[i] * abs(q) for i, q in positions.items())
    gross = sum(REFERENCE_GROSS[i] * abs(q) for i, q in positions.items())
    assert margin <= MARGIN_CAP and gross <= GROSS_CAP, 'scenario breaches account caps'
    return {'positions': positions, 'fees': fees, 'cash': INITIAL_CASH - fees,
            'held_margin': Fraction(margin), 'reference_gross': gross, 'notional': notional}


# Denomination demo books (make_bundles.EQUITY_BOOKS): best levels ES 7000.25 x2,
# MES 7000.25 x5, NES 7000.50 x20; the core keeps one candidate per target, so only the
# best level of each instrument is an action. Plans delivering exactly E atoms, with
# friction = sum over children of lots x (price - 7000) x multiplier + fee:
#   E = 127: 1 ES + 2 MES + 7 NES -> price 12.50 + 2.50 + 1.75 = 16.75, fees 10.00
#            -> 26.75 USD; the only other exact plan 1 ES + 1 MES + 17 NES -> 12.50 +
#            1.25 + 4.25 = 18.00, fees 19.00 -> 37.00 USD; 0 ES needs >= 77 NES (> 20).
#   E = 27:  2 MES + 7 NES -> 2.50 + 1.75 + 9.00 fees = 13.25 USD versus 1 MES + 17 NES
#            -> 1.25 + 4.25 + 18.00 = 23.50 USD; 27 NES exceeds the 20 offered.
DENOMINATION = {
    127: {'choice': {ES: 1, MES: 2, NES: 7}, 'friction': Fraction('26.75'),
          'runner_up': ({ES: 1, MES: 1, NES: 17}, Fraction('37.00'))},
    27: {'choice': {MES: 2, NES: 7}, 'friction': Fraction('13.25'),
         'runner_up': ({MES: 1, NES: 17}, Fraction('23.50'))},
}
DENOMINATION_PRICES = {ES: '7000.25', MES: '7000.25', NES: '7000.50'}


def denomination_friction(choice):
    """Price friction versus the 7000 reference plus fee-policy-1 fees, in USD."""
    total = Fraction(0)
    for instrument, lots in choice.items():
        multiplier = REFERENCE_GROSS[instrument] / 7000
        total += (Fraction(DENOMINATION_PRICES[instrument]) - 7000) * multiplier * lots
        total += child_fee(lots)
    return total


# Per-scenario expectations. 'children' lists the expected child orders as
# (instrument, side, endpoint, lots filled, limit price text); 'account' the wallet.
SCENARIOS = {
    'first-trade': {
        'parent': {'ft-1': {'outcome': 'FILLED', 'confirmed': 1}},
        'children': [(CL_M03, 'BUY', 1, 1, '70')],
        'account': account([(CL_M03, 1, '70')]),
    },
    # The publisher bundle's own scenario (scenarios/catalog-contract-v2/publisher,
    # scenarios/empty.json) rests the same M03 SELL 5 @ 70 at t=0: identical economics.
    'first-trade-t0': {
        'parent': {'ft-1': {'outcome': 'FILLED', 'confirmed': 1}},
        'children': [(CL_M03, 'BUY', 1, 1, '70')],
        'account': account([(CL_M03, 1, '70')]),
    },
    'two-segment': {
        'parent': {'cl-1': {'outcome': 'FILLED', 'confirmed': 1},
                   'es-1': {'outcome': 'FILLED', 'confirmed': 1}},
        'children': [(CL_M03, 'BUY', 1, 1, '70'), (ES, 'BUY', 2, 1, '7000.25')],
        'account': account([(CL_M03, 1, '70'), (ES, 1, '7000.25')]),
    },
    # The planner's own explanation must state these exact frictions (catalog Pref 7000):
    # the chosen selection 26.75 USD and the runner-up 1 ES + 1 MES + 17 NES 37.00 USD.
    'denomination': {
        'parent': {'nano-127': {'outcome': 'FILLED', 'confirmed': 127}},
        'decision': DENOMINATION[127],
        'children': [(ES, 'BUY', 2, 1, '7000.25'), (MES, 'BUY', 2, 2, '7000.25'),
                     (NES, 'BUY', 2, 7, '7000.50')],
        'account': account([(ES, 1, '7000.25'), (MES, 2, '7000.25'), (NES, 7, '7000.50')]),
    },
    # Fail-closed reconciliation (bundle fence-uncovered): the private economics of the
    # one fill are exactly first-trade's (BUY 1 M03 @ 70.00, fee 1 USD), but the CL
    # native channels are silent from before the order, so the public depletion its
    # PublicationFence names is never committed by the receiver. The parent therefore
    # never becomes terminal (outcome None) while the wave is BLOCKED; run_demo.py's
    # fence checks state the reconciliation expectations.
    'fence-uncovered': {
        'parent': {'fence-1': {'outcome': None, 'confirmed': 1}},
        'children': [(CL_M03, 'BUY', 1, 1, '70')],
        'account': account([(CL_M03, 1, '70')]),
    },
    # Recipe 7 over recipe 47 at matcher depth 2: (70.10 + 0.20 + 69.70) / 2 = 70.00 per
    # M01 lot, two lots per bundle; the direct M01 offer (70.40 x1) is never touched.
    'deep-depth2': {
        'parent': {'deep-1': {'outcome': 'FILLED', 'confirmed': 2}},
        'children': [(CL_M01, 'BUY', 1, 2, '70.00')],
        'account': account([(CL_M01, 2, '70.00')]),
    },
    # Paired control at matcher depth 1: the 70.00 row is analytical only, so the only
    # executable M01 liquidity is the direct 70.40 x1; the remainder is cancelled.
    'deep-depth1': {
        'parent': {'deep-1': {'outcome': None, 'confirmed': 1}},
        'children': [(CL_M01, 'BUY', 1, 1, '70.40')],
        'account': account([(CL_M01, 1, '70.40')]),
    },
    # 10 CL lots fit the 1,000,000 USD gross cap (10 x 70,000); 4 bins.
    'twap-cl': {
        'parent': {'twap-1': {'outcome': 'FILLED', 'confirmed': 10}},
        'releases': twap_releases(10, 4),
        'children_total': (CL_M03, 'BUY', 1, 10, '70'),
        'account': account([(CL_M03, q, '70') for q in twap_releases(10, 4)]),
    },
    'vwap-cl': {
        'parent': {'vwap-1': {'outcome': 'FILLED', 'confirmed': 10}},
        'releases': vwap_releases(10, [1, 2, 4, 3]),
        'children_total': (CL_M03, 'BUY', 1, 10, '70'),
        'account': account([(CL_M03, q, '70') for q in vwap_releases(10, [1, 2, 4, 3])]),
    },
    'twap-nes': {
        'parent': {'twap-27': {'outcome': 'FILLED', 'confirmed': 27}},
        'releases': twap_releases(27, 4),
        'children_total': (NES, 'BUY', 2, 27, '7000.50'),
        'account': account([(NES, q, '7000.50') for q in twap_releases(27, 4)]),
    },
    'vwap-nes': {
        'parent': {'vwap-27': {'outcome': 'FILLED', 'confirmed': 27}},
        'releases': vwap_releases(27, [1, 2, 4, 3]),
        'children_total': (NES, 'BUY', 2, 27, '7000.50'),
        'account': account([(NES, q, '7000.50') for q in vwap_releases(27, [1, 2, 4, 3])]),
    },
}

# Receiver-gap expectations (bundle gap-unrecovered), derived from the bundle and the
# receiver contract, never from a run:
#   * The CL native owner is incremental channel 101 (publisher configuration); its
#     definition loop 201 is lost on both paths from scenario t=0, before the first loop.
#   * FROM_PACKET_ONE holds every incremental packet from packet 1 while definitions are
#     unresolved, up to the binding's startup successor bound, publisher limits.json
#     `successor_packets` = 256 (spec 02 §5 "buffer incrementals within successor
#     bounds"). Packets 1..256 are held; packet 257 cannot be, so the receiver records ONE
#     channel-wide gap (instrument null) whose packet is the oldest unapplied packet, 1,
#     with reason DEFINITION_STARTUP_BOUND, and withdraws the owner on packet 257.
#   * Nothing can cover it: installation needs verified definitions (lost all run); a
#     native snapshot loop is only a candidate when anchored to a committed cut, and this
#     owner never commits; the publisher's recovery mode is LAB_ALRC_NATIVE_CUT_V1, whose
#     aggregate the receiver refuses (market_data/src/recovery.cpp, mode_unavailable ->
#     RECOVERY_CONTRACT_UNAVAILABLE). Each of the receiver's three attempts (fixed policy)
#     therefore fails with that reason and the episode ends RECOVERY_EXHAUSTED (terminal).
#   * The engine's readiness requires every receiver owner available, so it never reaches
#     RUNNING and a submission is refused RUN_NOT_RUNNING. The engine's other receiver
#     owner (102, segment 2) keeps its definitions and stays gap-free.
GAP = {
    'owner': 101,
    'healthy_owners': (102,),
    'reason': 'DEFINITION_STARTUP_BOUND',
    'gaps': [{'instrument': None, 'packet': 1, 'reason': 'DEFINITION_STARTUP_BOUND'}],
    'successor_packets': 256,
    'trigger_packet': 257,
    'recovery_attempts': 3,
    'recovery_failure': 'RECOVERY_CONTRACT_UNAVAILABLE',
}

# Market-data loss after RUNNING (bundle gap-post-running), derived from the bundle, the
# schedule arithmetic and the receiver contract, never from a run:
#   * The parent is BUY 10 LAB:CL:M03 TWAP over 20 s with the engine's 4 bins, so the
#     releases are twap_releases(10, 4) = [2, 3, 2, 3], one every 5 s from submission. Only
#     the first (2 lots) is due before the loss window opens (t = 3.0 s; submission follows
#     the M03 offer at t = 1.5 s), and it fills completely against SELL 12 @ 70.00.
#   * Every CL incremental packet published from the loss on is lost on BOTH paths, so
#     A/B arbitration cannot fill the hole. Exactly one is published (the 'lost' offer, the
#     channel's last packet); the CL snapshot loop keeps advertising it as the last
#     processed incremental packet. On the next loop the receiver withdraws owner 101
#     (market_data/src/receiver.cpp auxiliary_cut_evidence -> withdraw_for_gap: STALE,
#     reason AUXILIARY_TAIL_EVIDENCE) and arms the A/B repair deadline once (later loops
#     advertise no higher position); when it expires the owner is invalidated (INVALID 3)
#     with UNREPAIRED_GAP and a recovery episode starts, anchored after the last committed
#     cut. The publisher's recovery mode is LAB_ALRC_NATIVE_CUT_V1, whose aggregate the
#     receiver refuses (RECOVERY_CONTRACT_UNAVAILABLE), so each of the three attempts (fixed
#     policy: the first for UNREPAIRED_GAP, two RETRY) fails and the episode ends
#     RECOVERY_EXHAUSTED: terminal, synchronization FAILED (6), no automatic retry. The
#     export lists exactly those withdrawals on the owner's market.commit lines, then
#     ENGINE_STOP at the stop.
#   * From the withdrawal on, the core holds no executable CL candidate, so none of the
#     three later slices (3 + 2 + 3 = 8 lots) may create a child order. The account
#     therefore holds exactly the first slice: account([(M03, 2, '70')]). The parent stays
#     unfilled (confirmed 2 of 10) and cannot complete.
#   * Owner 102 (segment 2) is untouched and stays available.
GAP_POST_RUNNING = {
    'owner': 101,
    'healthy_owners': (102,),
    'target': 10,
    'releases': twap_releases(10, 4),
    'filled_before_loss': twap_releases(10, 4)[0],
    'bin_seconds': 5,
    'detection_reason': 'AUXILIARY_TAIL_EVIDENCE',
    'withdrawal_lines': ['AUXILIARY_TAIL_EVIDENCE', 'UNREPAIRED_GAP', 'RECOVERY_EXHAUSTED',
                         'ENGINE_STOP'],
    'request_reasons': ['UNREPAIRED_GAP', 'RETRY', 'RETRY'],
    'recovery_attempts': 3,
    'recovery_failure': 'RECOVERY_CONTRACT_UNAVAILABLE',
    # contracts::Validity / SynchronizationState (core/include/atlas/contracts/common.hpp).
    'final_validity': 3,
    'final_synchronization': 6,
}
SCENARIOS['gap-post-running'] = {
    'parent': {'gpr-1': {'outcome': None, 'confirmed': GAP_POST_RUNNING['filled_before_loss']}},
    'children': [(CL_M03, 'BUY', 1, GAP_POST_RUNNING['filled_before_loss'], '70')],
    'account': account([(CL_M03, GAP_POST_RUNNING['filled_before_loss'], '70')]),
}

# Missing publication fence (tag-three bundle fence-missing), derived from the bundle and
# the core/simulator source, never from a run:
#   * FENCE_DROP endpoint 1 count 1 is applied at t=1.5 s, before any engine order
#     (marketlab/src/exchange.cpp `Exchange::scripted` -> Gateway::drop_fences(1)). The
#     engine's only child on endpoint 1 is the BUY 1 M03 that trades, so
#     `Gateway::fence` skips exactly it: no PublicationFence (wire type 14) is ever sent,
#     replayed or carried on a status reply, while its OrderReports and its economic group
#     are delivered as usual.
#   * The group is a valid fact and the child is within its original quantity, so the
#     real ledger posts it (core/src/execution/ledger.cpp; correction_accounting.cpp
#     `original`): position 1 M03, fee policy 1 charges 1 USD, FEES_ONLY cash 999,999,
#     margin 5,000 and reference gross 70,000 -- exactly first-trade's account. The parent
#     confirms 1 lot, but it can never become terminal: terminal_guards (execution/src/
#     oms.cpp) require its open wave reconciled, and refresh_wave never reconciles a wave
#     whose executed child has no fence covering its history.
#   * When the wave lifetime (5 s) expires, expire_wave finds the wave privately resolved
#     with an executed child whose `fenced_through` is unset, so it becomes BLOCKED with
#     reason FENCE_MISSING (not FENCE_NOT_COVERED, which needs fences present). Source
#     holds stay published, no order is added and no account fence is raised (nothing is
#     inconsistent: one fact simply never arrives).
#   * Market data stays healthy: the public depletion IS published and committed by the
#     receiver; only the private association is missing. The stop drain can never finish
#     (the parent stays ACTIVE), so the core stops FAILED with SHUTDOWN_DRAIN_TIMEOUT.
FENCE_MISSING = {
    'instruction': 'fm-1',
    'reason': 'FENCE_MISSING',
    'endpoint': 1,
    'faults': ['FENCE_DROP'],
}
SCENARIOS['fence-missing'] = {
    'parent': {'fm-1': {'outcome': None, 'confirmed': 1}},
    'children': [(CL_M03, 'BUY', 1, 1, '70')],
    'account': account([(CL_M03, 1, '70')]),
}

# Late execution group (tag-three bundle late-group), derived from the bundle and the core,
# ledger and simulator source, never from a run:
#   * The BUY 1 M03 child fills 1 @ 70.00, is fenced and covered, its wave reconciles and
#     the parent ends FILLED (as first-trade) long before LATE_GROUP fires at t=11.5 s.
#   * Gateway::late_group repeats that group under a new execution ID with
#     cumulative_target_quantity 1 + 1 = 2, target 1, leaves 0, cumulative fee 2 USD, as
#     one ExecutionFragment (wire type 10) with no fence.
#   * The core passes it to finance (execution/src/oms.cpp apply_group posts every group
#     first). The accounting owner accepts the history step (cumulative 2 = 1 + 1, target
#     1 <= original 1), but the ledger's `synchronize` then refuses a posted history above
#     the child's original order (core/src/execution/reservations.cpp observe_posted:
#     posted 2 > original 1 -> EXECUTION_HISTORY_GAP), which throws a Quarantine for this
#     fact: the ledger state is rolled back to before the group, the quarantine and freeze
#     reason are retained, and the projected delta is `quarantined` with `account_fence`.
#   * So apply_group takes its quarantined branch and returns before the terminal-history
#     rule: it fences the account (account.fenced FINANCE_ACCOUNT_FENCE) and emits
#     execution.quarantined for the child with the ledger's reason as its detail
#     (FinancialDelta.quarantine_code = the first quarantined operation's code,
#     EXECUTION_HISTORY_GAP); no position, fee, cash, confirmed quantity or ledger revision
#     changes. The real ledger quarantines only a late group whose cumulative exceeds the
#     child's original quantity, as here; a late group within the
#     original quantity is posted by the real ledger and reaches the OMS terminal-history
#     rule (wave.late_execution, LATE_GROUP_AFTER_TERMINAL), which the late-group-within
#     bundle below demonstrates. Neither appears here. The decision is a committed
#     no-effect one under its own code EXECUTION_QUARANTINED (execution/src/oms.cpp,
#     apply_group's quarantined branch), never OK.
#   * The account fence latches (execution/src/oms.cpp fence_account), so a later
#     submission is refused by admit_parent with 503 ACCOUNT_FENCED before any parent,
#     grant, order or exposure exists. The engine's readiness gate account:fenced
#     (engine/src/host.cpp failed_gates) therefore fails from the fence to the stop: the
#     final trading_ready is false with failed_gates exactly [account:fenced] (no owner,
#     session or writer is broken).
#   * The parent stays TERMINAL FILLED with confirmed 1 (refresh_parent only corrects a
#     FILLED outcome on a residual, and nothing changed) and its wave stays reconciled. The
#     stop can therefore drain and seal: execution/src/core_runtime.cpp enters DRAINING
#     once no child is unresolved, every wave is reconciled and every requested dispatch
#     fence (including the account fence's) is acknowledged; the account fence itself only
#     blocks new work.
LATE_GROUP = {
    'instruction': 'lg-1',
    'account_fence': 'FINANCE_ACCOUNT_FENCE',
    'event': 'execution.quarantined',
    'detail': 'EXECUTION_HISTORY_GAP',
    'code': 'EXECUTION_QUARANTINED',
    'endpoint': 1,
    'faults': ['LATE_GROUP'],
    'absent_codes': ('LATE_GROUP_AFTER_TERMINAL', 'LATE_GROUP_AFTER_NATIVE_TERMINAL'),
    'failed_gates': ['account:fenced'],
    'refused': 'submit lg-2 BUY LAB:CL:M03 1 immediate 4',
}
SCENARIOS['late-group'] = {
    'parent': {'lg-1': {'outcome': 'FILLED', 'confirmed': 1}},
    'children': [(CL_M03, 'BUY', 1, 1, '70')],
    'account': account([(CL_M03, 1, '70')]),
}

# Late execution group within the original order (tag-three bundle late-group-within),
# derived from the bundle and the core, ledger and simulator source (the 60 s deadline
# floor and the held status request were first noticed in a development run, then traced
# to the source cited below; no number here is read from engine output):
#   * The engine sees SELL 2 + SELL 3 @ 70.00 as one 5-lot level and sizes its immediate
#     child to the parent remainder bounded by the public capacity
#     (execution/src/planning_coordinator.cpp: original = quantum x bundles), so the child
#     is BUY 5 IOC @ 70.00 (exchange children of the direct planner are IOC).
#   * FORWARDING_HOLD delays the child's NewOrder by 1.5 s; the 3-lot offer is cancelled
#     1.4 s after the offers (cancel_after_offer_ns), which is before any child sent after
#     the offers can be applied (sent at offer + x, applied at offer + x + 1.5 s), so
#     matching fills 2 against the 2-lot offer and the venue cancels the IOC remainder 3
#     (child.terminal IOC_REMAINDER_CANCELLED). The fill's fence covers the wave, which
#     reconciles. That the engine authorizes the child before its receiver commits the
#     cancel is a timing precondition, not a source fact; run_demo's TIMING PRECONDITION
#     check measures it.
#   * The child_status timer is armed at authorization and re-armed status_after_ns (1 s,
#     execution/include/atlas/execution/runtime_types.hpp) after the NewOrder's
#     frame_submitted transport outcome (execution/src/oms.cpp apply_transport), so it
#     fires about 1 s after the send. The held child's first report cannot arrive by
#     then, so the core sends at least one status request, and one more every
#     status_interval_ns (1 s, at most status_attempts = 3) while the child is not
#     terminal (execution/src/core_runtime.cpp; child.terminal disarms the timer, so no
#     request is ever sent for a terminal child). Each is held too, and its
#     reply repeats the already covered fence after the wave reconciled: one benign
#     wave.late_fence DUPLICATE (decision LATE_FENCE_DUPLICATE) per request. Recorded
#     runs saw the reports about 1.5 s after the send, so one request; a host on which
#     they take more than about 2 s sends a second. That bound is a timing assumption,
#     so run_demo reads the request count from the export and requires that many
#     DUPLICATEs (at least one).
#   * An immediate parent's deadline is at least 60 s (engine/src/commands.cpp), so the
#     scenario cancels it once the child has ended: residual 3 > 0, wave reconciled ->
#     CANCELLED_WITH_RESIDUAL (refresh_parent, cancel_requested), confirmed 2.
#   * Gateway::late_group repeats the 2-lot group under a new execution ID: target 2,
#     cumulative 2 + 2 = 4, leaves 0, cumulative fee 4 USD, no fence.
#   * The ledger posts it: the history step holds (4 = 2 + 2), target 2 <= original 5,
#     and the posted history 4 <= original 5 passes observe_posted, so nothing is
#     quarantined (contrast late-group). Position, fee and cash are credited.
#   * apply_group then sees a TERMINAL child whose terminal bound is max(native cumulative
#     2, historical 2) = 2 < 4: wave.late_execution AFTER_RECONCILED (the wave was
#     reconciled), parent deficit, account.fenced TERMINAL_HISTORY_EXCEEDED, and
#     freeze_session sets the decision code LATE_GROUP_AFTER_TERMINAL (kind fault,
#     exported as decision FAULT); child.fill 2 follows. No execution.quarantined and no
#     FINANCE_ACCOUNT_FENCE (the ledger did not quarantine). historical 4 <= original 5,
#     so no EXTERNAL_OVERFILL.
#   * The parent stays TERMINAL CANCELLED_WITH_RESIDUAL with confirmed 4: refresh_parent
#     corrects only a FILLED outcome, so no parent.outcome_corrected.
#   * The frozen session fails readiness gate session:0:frozen and the latched account
#     fence fails account:fenced (engine/src/host.cpp failed_gates, in that order), so
#     final trading_ready is false. No child is live, so no dispatch fence is requested
#     and the stop drains and seals (SEALED).
#   * As in late-group, a later submission is refused 503 ACCOUNT_FENCED.
LATE_GROUP_WITHIN = {
    'instruction': 'lw-1',
    'detail': 'AFTER_RECONCILED',
    'code': 'LATE_GROUP_AFTER_TERMINAL',
    'account_fence': 'TERMINAL_HISTORY_EXCEEDED',
    'original': 5,
    'first_fill': 2,
    'late_fill': 2,
    'child_terminal': 'IOC_REMAINDER_CANCELLED',
    'parent_reason': 'CANCELLED',
    'failed_gates': ['session:0:frozen', 'account:fenced'],
    'endpoint': 1,
    # The CL native incremental channel (owner 101, see GAP) and the bundle's cancel time
    # relative to the offers (make_bundles.WITHIN_CANCEL_NS; test_demo_bundles.py checks
    # the committed bundle agrees), which locate the cancel's market.commit exactly.
    'channel': 101,
    'cancel_after_offer_ns': 1_400_000_000,
    'faults': ['FORWARDING_HOLD', 'FORWARDING_HOLD', 'LATE_GROUP'],
    'refused': 'submit lw-2 BUY LAB:CL:M03 1 immediate 4',
}
SCENARIOS['late-group-within'] = {
    'parent': {'lw-1': {'outcome': 'CANCELLED_WITH_RESIDUAL', 'confirmed': 4}},
    'children': [(CL_M03, 'BUY', 1, 4, '70')],
    'account': account([(CL_M03, 4, '70')]),
}

# Self-consistency of the hand derivations above (run on import; cheap and exact).
assert twap_releases(27, 4) == [6, 7, 7, 7]
assert vwap_releases(27, [1, 2, 4, 3]) == [2, 6, 10, 9]
assert twap_releases(10, 4) == [2, 3, 2, 3]
assert vwap_releases(10, [1, 2, 4, 3]) == [1, 2, 4, 3]
for _e, _row in DENOMINATION.items():
    assert sum(NANO_ATOMS[i] * q for i, q in _row['choice'].items()) == _e
    assert denomination_friction(_row['choice']) == _row['friction']
    assert denomination_friction(_row['runner_up'][0]) == _row['runner_up'][1]
assert SCENARIOS['first-trade']['account']['fees'] == Fraction(1)
assert SCENARIOS['first-trade']['account']['cash'] == Fraction(999_999)
assert SCENARIOS['denomination']['account']['fees'] == Fraction(10)
assert GAP_POST_RUNNING['releases'] == [2, 3, 2, 3]
assert SCENARIOS['gap-post-running']['account']['fees'] == Fraction(2)
assert SCENARIOS['gap-post-running']['account']['held_margin'] == Fraction(10_000)
assert SCENARIOS['gap-post-running']['account']['reference_gross'] == Fraction(140_000)
# Neither tag-three fault changes the one credited fill: both keep first-trade's account.
assert SCENARIOS['fence-missing']['account'] == SCENARIOS['first-trade']['account']
assert SCENARIOS['late-group']['account'] == SCENARIOS['first-trade']['account']
# The late group is credited: 2 + 2 lots, one child's cumulative fee F(4) = 4 USD.
assert LATE_GROUP_WITHIN['first_fill'] + LATE_GROUP_WITHIN['late_fill'] <= \
    LATE_GROUP_WITHIN['original']
assert SCENARIOS['late-group-within']['account']['fees'] == Fraction(4)
assert SCENARIOS['late-group-within']['account']['cash'] == Fraction(999_996)
