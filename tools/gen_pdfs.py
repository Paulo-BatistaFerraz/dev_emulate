#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
Generate Belvedere-style task PDFs for each intern day.
Run from dev_emulate root: python tools/gen_pdfs.py
"""
import os
from reportlab.lib.pagesizes import letter
from reportlab.lib.styles import getSampleStyleSheet, ParagraphStyle
from reportlab.lib.units import inch
from reportlab.platypus import SimpleDocTemplate, Paragraph, Spacer, Table, TableStyle, HRFlowable
from reportlab.lib import colors
from reportlab.lib.enums import TA_CENTER

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DAYS = [
    {
        "day": 1,
        "ticket": "DEV-001",
        "filename": "DEV-001-oms-cancel-replace.pdf",
        "title": "OMS Cancel-Replace on PENDING_NEW Orders",
        "type": "Bug Fix",
        "grading": [
            "Correctness: state machine handles all legal transitions including cancel-replace on pending orders",
            "Test coverage: failing test passes; no regression in existing tests",
            "Code quality: minimal diff, no unnecessary changes outside state_machine.cpp",
            "Design: brief comment explaining why the transition is legal",
        ],
        "description": (
            "The order management system receives a cancel-replace request for an order "
            "that has been sent to the exchange but not yet acknowledged (PENDING_NEW state). "
            "The current state machine rejects this transition, causing the cancel-replace "
            "to silently fail. In production, this would leave the firm with an unhedged position "
            "during the exchange acknowledgment window -- a real risk event.\n\n"
            "Your task is to identify the missing transition, add it to the state machine, "
            "and make the pre-existing failing test pass."
        ),
        "specs": [
            ("File to fix", "oms/state_machine.cpp -- StateMachine::validate()"),
            ("Failing test", "tests/oms/test_state_machine.cpp::PendingAckCanBeCancelReplaced"),
            ("Reference", "oms/state_machine.hpp -- legal transition list in comments"),
            ("State enum", "interfaces/i_order.hpp -- OrderState"),
        ],
        "acceptance": [
            "StateMachine::validate(PendingAck, PendingCancel) returns true",
            "StateMachine::validate(PendingAck, Cancelled) returns true",
            "All previously passing state machine tests still pass",
            "One-line comment added explaining the real-world scenario",
        ],
    },
    {
        "day": 2,
        "ticket": "DEV-002",
        "filename": "DEV-002-vwap-design.pdf",
        "title": "Design Document: VWAP Execution Algorithm",
        "type": "Design Review",
        "grading": [
            "Completeness: all required sections present (problem, constraints, approach, alternatives, open questions)",
            "Correctness: VWAP formula and slice timing logic are mathematically sound",
            "Alternatives: at least one alternative approach considered with honest trade-offs",
            "Open questions: at least two real open questions that would need answering in production",
        ],
        "description": (
            "The trading desk wants a VWAP (Volume-Weighted Average Price) execution algorithm "
            "to replace manual trading of large parent orders. TWAP already exists "
            "(strategy/algos/twap_algo.hpp) and divides the order equally across time slices. "
            "VWAP should weight each slice proportionally to observed market volume, "
            "matching the natural flow of the market.\n\n"
            "Before writing any code, you must write a design document. "
            "The tech lead will review it and may push back. Only after approval "
            "do you proceed to implementation (DEV-003)."
        ),
        "specs": [
            ("Output file", "docs/design/vwap-algo.md"),
            ("Reference impl", "strategy/algos/twap_algo.hpp -- TWAP for comparison"),
            ("Interface", "interfaces/i_execution_algo.hpp -- must be implemented"),
            ("Stub", "strategy/algos/vwap_algo.hpp -- constructor signature specified"),
        ],
        "acceptance": [
            "docs/design/vwap-algo.md: Problem Statement, Constraints, Approach, Alternatives, Open Questions",
            "VWAP weighting formula is explicitly stated (not hand-waved)",
            "Edge case addressed: what happens when observed volume in a bucket is zero?",
            "At least one alternative approach described with trade-offs",
            "Tech lead approves before DEV-003 begins",
        ],
    },
    {
        "day": 3,
        "ticket": "DEV-003",
        "filename": "DEV-003-vwap-impl.pdf",
        "title": "Implement VWAP Execution Algorithm",
        "type": "Feature Implementation",
        "grading": [
            "Correctness: VWAP formula matches approved design doc",
            "Edge cases: zero-volume bucket handled (fallback to uniform slice)",
            "Test coverage: unit tests cover normal flow, zero volume, session-down, end-of-order",
            "Code quality: follows existing style from twap_algo.hpp",
        ],
        "description": (
            "Implement the VWAP algorithm based on the design document approved in DEV-002. "
            "The stub in strategy/algos/vwap_algo.hpp has the required constructor signature "
            "and the IExecutionAlgo interface to satisfy. TWAP in strategy/algos/twap_algo.hpp "
            "is your reference for style and structure.\n\n"
            "VWAP divides the parent order across N time buckets, weighting each bucket's "
            "child order size proportionally to the volume observed in that bucket. "
            "onSignal() fires at the end of each bucket (driven by the timer wheel)."
        ),
        "specs": [
            ("File to implement", "strategy/algos/vwap_algo.hpp (and optionally vwap_algo.cpp)"),
            ("Constructor", "VwapAlgo(ISession&, uint32_t total_qty, uint32_t num_buckets, uint64_t bucket_duration_ns)"),
            ("onBook", "Accumulate market volume per bucket from msg.qty"),
            ("onSignal", "Fire at bucket boundary -- compute weighted slice, send child order"),
            ("onFill", "Track filled qty via ExecutionAlgoBase::onFill()"),
        ],
        "acceptance": [
            "VwapAlgo compiles and implements IExecutionAlgo fully",
            "Zero-volume bucket falls back to uniform slice (total_qty / num_buckets)",
            "Unit test: 3 buckets with volumes [100,200,300] -> slices proportional to [1/6, 2/6, 3/6]",
            "Unit test: session-down during execution -> onSessionDown() halts slicing",
            "No changes to TWAP, EventLoop, or any interface file",
        ],
    },
    {
        "day": 4,
        "ticket": "DEV-004",
        "filename": "DEV-004-pnl-oncall.pdf",
        "title": "ONCALL: PnL Calculator Silent Overflow",
        "type": "Oncall / Debugging",
        "grading": [
            "Diagnosis: root cause correctly identified from symptoms alone",
            "Fix: minimal change that resolves overflow without changing behavior for normal inputs",
            "Regression test: LargePositionDoesNotOverflow test passes after fix",
            "Post-mortem: all required sections present (root cause, impact, fix, prevention)",
        ],
        "description": (
            "PAGE RECEIVED -- 09:14:32\n"
            "Source: HealthReporter / PnL drift alert\n"
            "Alert: 'AAPL position shows PnL of -$48,302 but expected +$24,997,000. "
            "No deploy in last 24 hours. Position size: 50,000 shares long at avg $500.'\n\n"
            "You are oncall. No hints are provided beyond what the telemetry shows. "
            "Diagnose the issue, fix it, write a post-mortem, and make the pre-existing "
            "failing test pass. The post-mortem is as important as the fix."
        ),
        "specs": [
            ("Telemetry", "telemetry/metrics -- check realized_pnl counter"),
            ("Suspect file", "risk/pnl_calculator.cpp -- onFill() implementation"),
            ("Failing test", "tests/risk/test_pnl_calculator.cpp::LargePositionDoesNotOverflow"),
            ("Post-mortem", "Write to docs/intern-log/day-4-postmortem.md"),
        ],
        "acceptance": [
            "Root cause identified: int32_t overflow in scaled PnL accumulator",
            "Fix: change int32_t to int64_t in onFill() accumulator",
            "LargePositionDoesNotOverflow test passes",
            "Post-mortem has: Timeline, Root Cause, Impact, Fix, Prevention",
            "Prevention includes overflow check recommendation",
        ],
    },
    {
        "day": 5,
        "ticket": "DEV-005",
        "filename": "DEV-005-rate-limiter.pdf",
        "title": "Add Token-Bucket Rate Limiter to Risk Pipeline",
        "type": "Feature Implementation",
        "grading": [
            "Correctness: token bucket replenishes at correct rate, burst handled properly",
            "Integration: RateLimitCheck registered between PositionCheck and KillSwitchCheck",
            "Test coverage: tests cover pass, reject, and replenish-then-pass scenarios",
            "Code quality: follows IRiskCheck pattern exactly -- no changes to RiskPipeline",
        ],
        "description": (
            "The risk team has flagged that there is no order-rate guard in the pre-trade "
            "risk pipeline. A misbehaving algo could flood the exchange with thousands of "
            "orders per second, triggering exchange-level throttle kicks and potential fines. "
            "Your task is to implement a token-bucket rate limiter as an IRiskCheck "
            "and register it in the standard pre-trade pipeline.\n\n"
            "The stub in risk/checks/rate_limit_check.hpp has the class declaration. "
            "The pattern to follow is risk/checks/position_check.hpp."
        ),
        "specs": [
            ("Stub to implement", "risk/checks/rate_limit_check.hpp"),
            ("Register in", "risk/pre_trade_checks.cpp -- between PositionCheck and KillSwitchCheck"),
            ("Algorithm", "Token bucket: capacity = max_rate_per_sec, refill rate = max_rate_per_sec/sec"),
            ("Clock", "Use std::chrono::steady_clock for time delta between calls"),
        ],
        "acceptance": [
            "RateLimitCheck implements IRiskCheck correctly (noexcept, returns RiskResult)",
            "Token bucket replenishes proportionally to elapsed time",
            "Bucket capped at max_rate_per_sec (no burst accumulation beyond capacity)",
            "Registered in PreTradeChecks between PositionCheck and KillSwitchCheck",
            "Unit test: 100 orders in 1ms at limit=50/sec -> first 50 pass, next 50 rejected",
            "Unit test: wait 1 second -> bucket refills -> orders pass again",
        ],
    },
    {
        "day": 6,
        "ticket": "DEV-006",
        "filename": "DEV-006-book-perf.pdf",
        "title": "Book Builder p99 Latency Spike Investigation",
        "type": "Performance Investigation",
        "grading": [
            "Diagnosis: root cause identified via benchmark, not just guessing",
            "Fix: std::map replaced with std::unordered_map in the correct location",
            "Measurement: before/after benchmark numbers documented",
            "Correctness: all book_builder tests still pass after the change",
        ],
        "description": (
            "Telemetry (telemetry/latency_probe.hpp) is showing p99 book update latency "
            "spiking to 15-20 microseconds during high-throughput periods (>100k msgs/sec). "
            "p50 is fine at ~200ns, but p99 is unacceptable for a collocated system targeting "
            "sub-microsecond strategy response times.\n\n"
            "Your task is to run the existing benchmark (bench/book_builder_bench.cpp), "
            "identify the bottleneck in market_data/book_builder.cpp, fix it, "
            "and re-run the benchmark to confirm improvement."
        ),
        "specs": [
            ("Benchmark", "bench/book_builder_bench.cpp -- run before and after fix"),
            ("Suspect file", "market_data/book_builder.cpp -- internal order tracking"),
            ("Hot path", "onAdd / onCancel / onDelete -- called on every ITCH message"),
            ("Fix location", "The order_ref -> OrderEntry lookup map in book_builder.cpp"),
        ],
        "acceptance": [
            "Root cause: std::map<uint64_t,OrderEntry> causes O(log n) per ITCH message",
            "Fix: replace with std::unordered_map<uint64_t,OrderEntry>",
            "All tests/market_data/test_book_builder.cpp tests still pass",
            "Benchmark shows measurable improvement (document ns/msg before and after)",
            "Day 6 log in docs/intern-log/day-6.md includes benchmark numbers",
        ],
    },
    {
        "day": 7,
        "ticket": "DEV-007",
        "filename": "DEV-007-spsc-eventloop.pdf",
        "title": "Wire SPSC Queue into EventLoop + Week Demo",
        "type": "Integration + Demo",
        "grading": [
            "Correctness: SpscQueue decouples feed thread from strategy thread",
            "Thread safety: no data races (push feed thread, pop strategy thread)",
            "Benchmark: throughput measured before and after",
            "Demo: coherent narrative covering all 7 tickets",
        ],
        "description": (
            "The EventLoop currently calls algo_.onBook() synchronously from the feed thread "
            "-- meaning the strategy thread and feed thread are the same thread. "
            "Under load, a slow strategy computation blocks the feed, causing dropped messages.\n\n"
            "Wire in the SpscQueue from infra/threading/spsc_queue.hpp to decouple them: "
            "the feed thread pushes MDMessage objects into the queue, and a dedicated "
            "strategy thread drains the queue and calls onBook(). "
            "After the implementation, prepare a 10-minute demo of your week's work."
        ),
        "specs": [
            ("Queue", "infra/threading/spsc_queue.hpp -- SpscQueue<MDMessage, 4096>"),
            ("Modify", "strategy/event_loop.hpp -- add queue_, modify onBook(), add process()"),
            ("Wire in", "main.cpp -- launch strategy thread calling loop.process()"),
            ("Benchmark", "bench/spsc_queue_bench.cpp -- compare sync vs queued throughput"),
        ],
        "acceptance": [
            "EventLoop::onBook() pushes to SpscQueue (feed thread, non-blocking)",
            "EventLoop::process() drains queue and calls algo_.onBook() (strategy thread)",
            "main.cpp launches std::thread running process() in a spin loop",
            "bench/spsc_queue_bench shows throughput improvement",
            "Demo script at docs/intern-log/day-7-demo.md (10 bullet points)",
        ],
    },
]


def build_pdf(day_data: dict, output_path: str) -> None:
    doc = SimpleDocTemplate(
        output_path,
        pagesize=letter,
        leftMargin=1 * inch,
        rightMargin=1 * inch,
        topMargin=1 * inch,
        bottomMargin=1 * inch,
    )
    styles = getSampleStyleSheet()

    title_style = ParagraphStyle(
        'CustomTitle', parent=styles['Title'],
        fontSize=18, spaceAfter=4,
        textColor=colors.HexColor('#1a1a2e'),
    )
    subtitle_style = ParagraphStyle(
        'Subtitle', parent=styles['Normal'],
        fontSize=11, textColor=colors.HexColor('#444444'),
        spaceAfter=2, alignment=TA_CENTER,
    )
    h2_style = ParagraphStyle(
        'H2', parent=styles['Heading2'],
        fontSize=12, textColor=colors.HexColor('#1a1a2e'),
        spaceBefore=14, spaceAfter=4,
    )
    body_style = ParagraphStyle(
        'Body', parent=styles['Normal'],
        fontSize=10, leading=15, spaceAfter=6,
    )
    bullet_style = ParagraphStyle(
        'Bullet', parent=styles['Normal'],
        fontSize=10, leading=15,
        leftIndent=18, bulletIndent=6, spaceAfter=3,
    )

    story = []

    story.append(Paragraph("dev_emulate -- Trading Systems Internship", subtitle_style))
    story.append(Paragraph(
        f"Day {day_data['day']} &nbsp;|&nbsp; {day_data['ticket']} &nbsp;|&nbsp; {day_data['type']}",
        subtitle_style,
    ))
    story.append(Spacer(1, 8))
    story.append(Paragraph(day_data['title'], title_style))
    story.append(HRFlowable(width="100%", thickness=1.5, color=colors.HexColor('#1a1a2e')))
    story.append(Spacer(1, 10))

    story.append(Paragraph("Instructions", h2_style))
    story.append(Paragraph(
        "Complete this ticket independently. You may reference the codebase, "
        "comments, and bug hint files in docs/bugs/. Do not read the Answer section "
        "of the hint file until you have made a genuine attempt. "
        "When done, present your changes to the tech lead for code review.",
        body_style,
    ))

    story.append(Paragraph("Grading Criteria (in priority order)", h2_style))
    for i, c in enumerate(day_data['grading'], 1):
        story.append(Paragraph(f"{i}. {c}", bullet_style))

    story.append(Paragraph("Project Description", h2_style))
    for para in day_data['description'].split('\n\n'):
        story.append(Paragraph(para.replace('\n', ' '), body_style))

    if day_data.get('specs'):
        story.append(Paragraph("Technical Reference", h2_style))
        table_data = [["Item", "Detail"]]
        for label, detail in day_data['specs']:
            table_data.append([label, detail])
        t = Table(table_data, colWidths=[1.6 * inch, 4.9 * inch])
        t.setStyle(TableStyle([
            ('BACKGROUND',    (0, 0), (-1, 0),  colors.HexColor('#1a1a2e')),
            ('TEXTCOLOR',     (0, 0), (-1, 0),  colors.white),
            ('FONTNAME',      (0, 0), (-1, 0),  'Helvetica-Bold'),
            ('FONTSIZE',      (0, 0), (-1, 0),  10),
            ('FONTSIZE',      (0, 1), (-1, -1), 9),
            ('FONTNAME',      (0, 1), (-1, -1), 'Courier'),
            ('ROWBACKGROUNDS',(0, 1), (-1, -1), [colors.HexColor('#f5f5f5'), colors.white]),
            ('GRID',          (0, 0), (-1, -1), 0.5, colors.HexColor('#cccccc')),
            ('VALIGN',        (0, 0), (-1, -1), 'TOP'),
            ('TOPPADDING',    (0, 0), (-1, -1), 5),
            ('BOTTOMPADDING', (0, 0), (-1, -1), 5),
            ('LEFTPADDING',   (0, 0), (-1, -1), 8),
        ]))
        story.append(t)

    story.append(Paragraph("Acceptance Criteria", h2_style))
    for i, c in enumerate(day_data['acceptance'], 1):
        story.append(Paragraph(f"{i}. {c}", bullet_style))

    story.append(Paragraph("Deliverables", h2_style))
    story.append(Paragraph("Return the following when presenting to the tech lead:", body_style))
    story.append(Paragraph("1. The modified source file(s)", bullet_style))
    story.append(Paragraph("2. Passing test output (ctest or individual test run)", bullet_style))
    story.append(Paragraph("3. Brief explanation of your diagnosis / approach", bullet_style))
    if day_data['day'] == 4:
        story.append(Paragraph("4. Post-mortem at docs/intern-log/day-4-postmortem.md", bullet_style))
    if day_data['day'] == 7:
        story.append(Paragraph("4. Demo script at docs/intern-log/day-7-demo.md", bullet_style))

    doc.build(story)
    print(f"  Generated: {output_path}")


def main():
    for day in DAYS:
        out_dir = os.path.join(BASE, "docs", "days", f"day-{day['day']}")
        os.makedirs(out_dir, exist_ok=True)
        out_path = os.path.join(out_dir, day['filename'])
        build_pdf(day, out_path)
    print("All PDFs generated.")


if __name__ == "__main__":
    main()
