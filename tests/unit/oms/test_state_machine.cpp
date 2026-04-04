// =============================================================================
// tests/unit/oms/test_state_machine.cpp
// =============================================================================
//
// Unit tests for StateMachine::validate().
//
// DAY 1 TICKET — DEV-001
// ----------------------
// Two tests in this file are intentionally failing. Your job today:
//
//   1. Run the tests.  Observe: PendingAckCanBeCancelReplaced FAILS.
//   2. Read the failing test(s) to understand WHAT should be true.
//   3. Read oms/state_machine.cpp to understand WHY it currently fails.
//   4. Fix the bug. One or two lines.
//   5. Run again. All green.
//
// DO NOT just change the test to pass — fix the production code.
//
// WHY THIS MATTERS IN PRODUCTION
// --------------------------------
// Cancel-replace requests can arrive at the exchange before the order ack
// arrives back at us (latency asymmetry). If the state machine rejects the
// PendingAck → PendingCancel transition, the OMS drops the cancel-replace
// silently. The original order stays live on the book with the wrong price.
//
// This kind of bug is invisible in testing (you never test sub-millisecond
// timing windows) and surfaces only in production during volatile markets.
//
// =============================================================================

#include "../../../oms/state_machine.hpp"
#include <gtest/gtest.h>

// =============================================================================
// Helpers
// =============================================================================

static bool ok(OrderState from, OrderState to) {
    return StateMachine::validate(from, to);
}

// Shorthand aliases for readability in test bodies
static constexpr auto N  = OrderState::New;
static constexpr auto PA = OrderState::PendingAck;
static constexpr auto A  = OrderState::Acked;
static constexpr auto PF = OrderState::PartialFill;
static constexpr auto F  = OrderState::Filled;
static constexpr auto PC = OrderState::PendingCancel;
static constexpr auto C  = OrderState::Cancelled;
static constexpr auto R  = OrderState::Rejected;

// =============================================================================
// Green path — these should all pass even BEFORE the DEV-001 fix
// =============================================================================

TEST(StateMachine, NewToPendingAck) {
    EXPECT_TRUE(ok(N, PA));
}

TEST(StateMachine, PendingAckToAcked) {
    EXPECT_TRUE(ok(PA, A));
}

TEST(StateMachine, PendingAckToRejected) {
    EXPECT_TRUE(ok(PA, R));
}

TEST(StateMachine, AckedToPartialFill) {
    EXPECT_TRUE(ok(A, PF));
}

TEST(StateMachine, AckedToFilled) {
    EXPECT_TRUE(ok(A, F));
}

TEST(StateMachine, AckedToPendingCancel) {
    EXPECT_TRUE(ok(A, PC));
}

TEST(StateMachine, PartialFillToFilled) {
    EXPECT_TRUE(ok(PF, F));
}

TEST(StateMachine, PartialFillToPendingCancel) {
    EXPECT_TRUE(ok(PF, PC));
}

TEST(StateMachine, PendingCancelToCancelled) {
    EXPECT_TRUE(ok(PC, C));
}

// RACE CONDITION: fill arrived AFTER we sent the cancel — must be legal.
// In volatile markets this happens on almost every cancel attempt.
TEST(StateMachine, PendingCancelToFilled_RaceCondition) {
    EXPECT_TRUE(ok(PC, F));
}

// =============================================================================
// DEV-001 FAILING TESTS
// =============================================================================
// These two tests FAIL until you fix oms/state_machine.cpp.
//
// The scenario:
//   1. Strategy sends a limit order.       → state: New
//   2. OMS calls execute() on the order.   → state: PendingAck
//   3. Strategy wants to cancel-replace before the ack arrives.
//      (The exchange is slow; our cancel logic doesn't wait for ack.)
//   4. OMS calls cancel() on the order.    → should become: PendingCancel
//
// Currently validate(PendingAck, PendingCancel) returns false.
// The OMS WARN-logs the illegal transition and drops the cancel.
// The order stays live at the wrong price.
//
// Your fix: add the two missing cases to the PendingAck branch in
//           validate() in oms/state_machine.cpp.
// =============================================================================

TEST(StateMachine, PendingAckCanBeCancelReplaced) {
    // FAILS before fix: cancel-replace before ack should be legal.
    EXPECT_TRUE(ok(PA, PC))
        << "DEV-001: PendingAck -> PendingCancel must be allowed. "
           "A cancel-replace can arrive before the exchange acks the order. "
           "Fix: add case OrderState::PendingCancel to the PendingAck branch "
           "in oms/state_machine.cpp";
}

TEST(StateMachine, PendingAckCanBeCancelledDirectly) {
    // FAILS before fix: some venues send a cancel-on-reject before the ack.
    // The order is refused before it was ever live. We should accept Cancelled.
    
    EXPECT_TRUE(ok(PA, C))
        << "DEV-001: PendingAck -> Cancelled must be allowed on some venues. "
           "Fix: add case OrderState::Cancelled to the PendingAck branch "
           "in oms/state_machine.cpp";
}

// =============================================================================
// Red path — illegal transitions must return false
// =============================================================================

TEST(StateMachine, CannotFillBeforeSend) {
    EXPECT_FALSE(ok(N, F));   // you can't fill what the exchange never saw
}

TEST(StateMachine, CannotCancelBeforeSend) {
    EXPECT_FALSE(ok(N, C));
}

TEST(StateMachine, FilledIsTerminal) {
    EXPECT_FALSE(ok(F, A));
    EXPECT_FALSE(ok(F, PC));
    EXPECT_FALSE(ok(F, C));
    EXPECT_FALSE(ok(F, PF));
}

TEST(StateMachine, CancelledIsTerminal) {
    EXPECT_FALSE(ok(C, A));
    EXPECT_FALSE(ok(C, F));
    EXPECT_FALSE(ok(C, PA));
}

TEST(StateMachine, RejectedIsTerminal) {
    EXPECT_FALSE(ok(R, A));
    EXPECT_FALSE(ok(R, PA));
    EXPECT_FALSE(ok(R, PF));
}

TEST(StateMachine, PendingCancelCannotGoBackToAcked) {
    EXPECT_FALSE(ok(PC, A));   // can't un-cancel
}

TEST(StateMachine, PendingCancelPartialFillIsSuspicious) {
    // A partial fill after our cancel was sent is considered suspicious:
    // the fill should have moved us to Filled or stayed at PendingCancel.
    // We conservatively reject this transition to flag anomalies.
    EXPECT_FALSE(ok(PC, PF));
}
