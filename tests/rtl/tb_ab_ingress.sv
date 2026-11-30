`timescale 1ns/1ps

// Verify the merged output against explicit message ranges, independently of
// the receiver's internal bank selection, arbitration and timeout state.
module tb_ab_ingress;
    wire conservative_done, trusted_done, deadline_done;
    ab_ingress_scenarios conservative (.done(conservative_done));
    ab_ingress_scenarios #(.TRUST_ABORT_HEADER(1)) protected_header (.done(trusted_done));
    ab_ingress_scenarios #(.GAP_WAIT_CYCLES(1)) deadline (.done(deadline_done));
    initial begin
        wait (conservative_done && trusted_done && deadline_done);
        $display("RTL_TEST_PASS: tb_ab_ingress");
        $finish;
    end
endmodule

module ab_ingress_scenarios #(
    parameter bit TRUST_ABORT_HEADER = 0,
    parameter integer GAP_WAIT_CYCLES = 64
) (output reg done = 0);
    reg clk = 0;
    always #5 clk = !clk;
    reg rst_n = 0;
    reg [127:0] s_axis_tdata = 0;
    reg [15:0] s_axis_tkeep = 0;
    reg [1:0] s_axis_tvalid = 0, s_axis_tlast = 0, s_axis_tuser = 0;
    wire [1:0] s_axis_tready;
    reg cfg_valid = 0;
    wire cfg_ready;
    reg [79:0] cfg_session = 80'h4142434445464748494a;
    reg [63:0] cfg_next_sequence = 100;
    wire [63:0] m_axis_tdata;
    wire [7:0] m_axis_tkeep;
    wire m_axis_tvalid, m_axis_tlast;
    reg m_axis_tready = 0;
    wire [79:0] m_order_session;
    wire [63:0] m_order_sequence;
    wire m_order_packet_last;
    wire m_completion_valid;
    reg m_completion_ready = 0;
    wire [79:0] m_completion_session;
    wire [63:0] m_completion_first_sequence, m_completion_next_sequence;
    wire [15:0] m_completion_message_count;
    wire [31:0] m_completion_record_count;
    wire recovery_needed, waiting_for_copy, caught_up, idle;
    wire [3:0] fault_code;
    wire [63:0] fault_sequence, next_sequence;

    if (TRUST_ABORT_HEADER) begin : protected_shell
        nexus_ab_mold_ingress #(.MAX_PACKET_BYTES(160), .GAP_WAIT_CYCLES(GAP_WAIT_CYCLES),
                                .TRUST_ABORT_HEADER(1)) dut (.*);
    end else begin : default_shell
        nexus_ab_mold_ingress #(.MAX_PACKET_BYTES(160), .GAP_WAIT_CYCLES(GAP_WAIT_CYCLES)) dut (.*);
    end

    reg [63:0] record_sequence [0:31], completion_first [0:31];
    reg record_is_last [0:31];
    integer completion_messages [0:31], completion_records [0:31];
    integer expected_records = 0, expected_descriptors = 0;
    integer records = 0, descriptors = 0, word_index = 0, records_in_batch = 0;
    integer cycles = 0, waiting_cycles = 0;
    reg hold_records = 0, hold_completions = 0;
    reg [63:0] cursor = 0;
    wire [217:0] order_bus = {m_order_session, m_order_sequence, m_order_packet_last,
                              m_axis_tdata, m_axis_tkeep, m_axis_tlast};
    wire [255:0] completion_bus = {m_completion_session, m_completion_first_sequence,
                                   m_completion_next_sequence, m_completion_message_count,
                                   m_completion_record_count};
    reg [217:0] held_word;
    reg [255:0] held_descriptor;
    reg word_stalled = 0, descriptor_stalled = 0;

    task automatic expect_order(input [63:0] seq_num, input last_message);
        record_sequence[expected_records] = seq_num;
        record_is_last[expected_records] = last_message;
        expected_records = expected_records + 1;
    endtask

    task automatic expect_completion(input [63:0] first, input integer messages, input integer adds);
        completion_first[expected_descriptors] = first;
        completion_messages[expected_descriptors] = messages;
        completion_records[expected_descriptors] = adds;
        expected_descriptors = expected_descriptors + 1;
    endtask

    always @(negedge clk) begin
        m_axis_tready <= !hold_records && (cycles % 5 != 2);
        m_completion_ready <= !hold_completions && (cycles % 3 != 1);
    end

    reg [63:0] expected_word;
    always @(posedge clk) begin
        cycles = cycles + 1;
        if (cycles > 2500) $fatal(1, "A/B arbitration watchdog at cursor %0d", cursor);
        if (rst_n) begin
            if ((recovery_needed || waiting_for_copy) && caught_up)
                $fatal(1, "Unresolved input advertised a current book");
            waiting_cycles = waiting_for_copy ? waiting_cycles + 1 : 0;
            if (word_stalled && (!m_axis_tvalid || order_bus !== held_word))
                $fatal(1, "Record changed while stalled");
            if (descriptor_stalled && (!m_completion_valid || completion_bus !== held_descriptor))
                $fatal(1, "Descriptor changed while stalled");
            word_stalled = m_axis_tvalid && !m_axis_tready;
            descriptor_stalled = m_completion_valid && !m_completion_ready;
            held_word = order_bus;
            held_descriptor = completion_bus;
            if (m_axis_tvalid) begin
                if (records >= expected_records || descriptors >= expected_descriptors ||
                    records_in_batch >= completion_records[descriptors])
                    $fatal(1, "Unexpected record %0d at cursor %0d", m_order_sequence, cursor);
                case (word_index)
                    0: expected_word = record_sequence[records];
                    1: expected_word = 64'h123456789abc;
                    2: expected_word = 64'h00000063000000fa;
                    3: expected_word = 64'h00010007;
                endcase
                if (m_order_sequence !== record_sequence[records] ||
                    m_order_session !== cfg_session || m_order_packet_last !== record_is_last[records] ||
                    m_axis_tkeep !== 8'hff || m_axis_tlast !== (word_index == 3) ||
                    m_axis_tdata !== expected_word)
                    $fatal(1, "Record %0d word %0d mismatch: expected seq %0d data %h, got seq %0d data %h",
                           records, word_index, record_sequence[records], expected_word, m_order_sequence, m_axis_tdata);
                if (m_axis_tready) begin
                    if (word_index == 3) begin
                        records = records + 1;
                        records_in_batch = records_in_batch + 1;
                    end
                    word_index = (word_index + 1) % 4;
                end
            end
            if (m_completion_valid) begin
                if (descriptors >= expected_descriptors || word_index != 0 ||
                    records_in_batch != completion_records[descriptors] ||
                    m_completion_session !== cfg_session ||
                    m_completion_first_sequence !== completion_first[descriptors] ||
                    m_completion_next_sequence !== completion_first[descriptors] + completion_messages[descriptors] ||
                    m_completion_message_count !== completion_messages[descriptors] ||
                    m_completion_record_count !== completion_records[descriptors])
                    $fatal(1, "Unexpected descriptor at cursor %0d, got [%0d,%0d) with %0d records",
                           cursor, m_completion_first_sequence, m_completion_next_sequence, m_completion_record_count);
                if (m_completion_ready) begin
                    cursor = m_completion_next_sequence;
                    descriptors = descriptors + 1;
                    records_in_batch = 0;
                end
            end
            if (cfg_valid && cfg_ready) cursor = cfg_next_sequence;
            #1;
            if (next_sequence !== cursor)
                $fatal(1, "Checkpoint changed without a matching retirement or configuration");
        end
    end

    task automatic configure(input [63:0] first);
        @(negedge clk);
        cfg_next_sequence = first;
        cfg_valid = 1;
        @(posedge clk);
        while (!cfg_ready) @(posedge clk);
        @(negedge clk);
        cfg_valid = 0;
        if (recovery_needed || next_sequence !== first || fault_code != 0)
            $fatal(1, "Checkpoint failed to rearm the merger");
    endtask

    // Each bit selects an Add Order (1) or System Event (0). The order ID
    // equals its Mold sequence to make prefix trimming observable on the wire.
    task automatic frame(input integer port, input [63:0] first, input integer count,
                         input [2:0] add_mask, input bad_last, input integer truncate_to = 0,
                         input integer abort_word = -1, input invalid_side = 0);
        reg [7:0] packet [0:159];
        reg [63:0] id;
        reg [47:0] timestamp_value;
        integer size, i, j, lane, body;
        begin
            timestamp_value = 48'h123456789abc;
            for (i = 0; i < 160; i = i + 1) packet[i] = 0;
            for (i = 0; i < 10; i = i + 1) packet[i] = cfg_session[(9-i)*8 +: 8];
            for (i = 0; i < 8; i = i + 1) packet[10+i] = first[(7-i)*8 +: 8];
            packet[18] = count[15:8];
            packet[19] = count[7:0];
            size = 20;
            for (j = 0; j < count && count != 16'hffff; j = j + 1) begin
                body = size + 2;
                if (add_mask[j]) begin
                    id = first + j;
                    packet[size+1] = 36;
                    packet[body] = "A";
                    packet[body+2] = 7;
                    for (i = 0; i < 6; i = i + 1)
                        packet[body+5+i] = timestamp_value[(5-i)*8 +: 8];
                    for (i = 0; i < 8; i = i + 1) packet[body+11+i] = id[(7-i)*8 +: 8];
                    packet[body+19] = "B";
                    packet[body+23] = 99;
                    packet[body+35] = 250;
                    size = body + 36;
                end else begin
                    packet[size+1] = 12;
                    packet[body] = "S";
                    packet[body+11] = "O";
                    size = body + 12;
                end
            end
            // With no independent header protection, retain a bounded error by
            // damaging the payload framing on a transport-verified datagram.
            if (bad_last && !TRUST_ABORT_HEADER) size = size - 1;
            if (invalid_side) packet[41] = "?";
            if (truncate_to != 0) size = truncate_to;
            @(negedge clk);
            for (i = 0; i < size; i = i + 8) begin
                for (lane = 0; lane < 8; lane = lane + 1) begin
                    s_axis_tkeep[port*8+lane] = i + lane < size;
                    s_axis_tdata[port*64+lane*8 +: 8] = i + lane < size ? packet[i+lane] : 0;
                end
                s_axis_tvalid[port] = 1;
                s_axis_tlast[port] = i + 8 >= size;
                s_axis_tuser[port] = (s_axis_tlast[port] && bad_last && TRUST_ABORT_HEADER) ||
                                     (i / 8 == abort_word);
                @(posedge clk);
                while (!s_axis_tready[port]) @(posedge clk);
                @(negedge clk);
            end
            s_axis_tvalid[port] = 0;
            s_axis_tlast[port] = 0;
            s_axis_tuser[port] = 0;
        end
    endtask

    task automatic drain;
        while ((descriptors != expected_descriptors || !idle) && !recovery_needed) @(negedge clk);
        if (records != expected_records || descriptors != expected_descriptors || recovery_needed)
            $fatal(1, "Missing record or unexpected recovery at end of batch");
    endtask

    if (GAP_WAIT_CYCLES == 1) begin : last_wait_edge
        integer edge_number = 0, tlast_a, tlast_b;
        always @(posedge clk) begin
            edge_number = edge_number + 1;
            if (s_axis_tvalid[0] && s_axis_tready[0] && s_axis_tlast[0]) tlast_a = edge_number;
            if (s_axis_tvalid[1] && s_axis_tready[1] && s_axis_tlast[1]) tlast_b = edge_number;
        end

        // A's complete future packet opens the window. B's equal-length
        // repair finishes one clock later, or two clocks later in the late case.
        task automatic deadline_pair(input [63:0] first, input integer skew, input damaged);
            configure(first);
            if (skew == 1 && !damaged) begin
                expect_order(first, 1);
                expect_completion(first, 1, 1);
                expect_order(first + 1, 1);
                expect_completion(first + 1, 1, 1);
            end
            fork
                frame(0, first + 1, 1, 3'b001, 0);
                begin
                    repeat (skew) @(negedge clk);
                    frame(1, first, 1, 3'b001, 0, 0, damaged ? 7 : -1);
                end
            join
            if (tlast_b - tlast_a != skew) $fatal(1, "Unexpected TLAST spacing");
            if (skew == 1 && !damaged) begin
                drain();
                if (!caught_up || next_sequence != first + 2)
                    $fatal(1, "Final-edge repair did not restore the cursor");
            end else begin
                if (!recovery_needed || fault_code != 4 || fault_sequence != first)
                    $fatal(1, "Late or damaged repair extended the deadline");
                wait (idle);
            end
        endtask

        // Both B slots are complete before A retires. A duplicate hides the
        // second slot, which can contain the repair or another future packet.
        task automatic buffered_pair(input [63:0] first, input has_repair);
            configure(first);
            hold_completions = 1;
            expect_order(first, 1);
            expect_completion(first, 1, 1);
            if (has_repair) begin
                expect_order(first + 1, 1);
                expect_completion(first + 1, 1, 1);
                expect_order(first + 2, 1);
                expect_completion(first + 2, 1, 1);
            end
            frame(0, first, 1, 3'b001, 0);
            wait (m_completion_valid);
            frame(0, first + 2, 1, 3'b001, 0);
            frame(1, first, 1, 3'b001, 0);
            frame(1, first + (has_repair ? 1 : 3), 1, 3'b001, 0);
            hold_completions = 0;
            if (has_repair) begin
                drain();
                if (!caught_up || next_sequence != first + 3)
                    $fatal(1, "Buffered repair failed behind a duplicate");
            end else begin
                wait (next_sequence == first + 1);
                @(posedge clk);
                @(negedge clk);
                if (!recovery_needed || fault_code != 4 || fault_sequence != first + 1)
                    $fatal(1, "Buffered future traffic extended the deadline");
                wait (idle);
            end
        endtask

        task automatic control_at_deadline(input [63:0] first, input terminal_packet);
            configure(first);
            fork
                frame(0, first, 1, 0, 0, 16);
                frame(1, first, terminal_packet ? 16'hffff : 0, 0, 0);
            join
            if (tlast_b - tlast_a != 1) $fatal(1, "Control packet missed the last wait edge");
            wait (recovery_needed && idle);
            if (next_sequence !== first || fault_sequence !== first ||
                fault_code !== (terminal_packet ? 4'd7 : 4'd4))
                $fatal(1, "Incorrect terminal classification at the deadline");
        endtask

        initial begin
            repeat (3) @(negedge clk);
            rst_n = 1;
            deadline_pair(100, 1, 0);
            deadline_pair(110, 2, 0);
            deadline_pair(120, 1, 1);
            buffered_pair(200, 1);
            buffered_pair(210, 0);
            control_at_deadline(220, 1);
            control_at_deadline(230, 0);
            done = 1;
        end
    end else initial begin
        repeat (3) @(negedge clk);
        rst_n = 1;
        if (!recovery_needed) $fatal(1, "A checkpoint must be required on reset");
        configure(100);

        // Even a complete Add in an earlier beat of this packet is discarded.
        frame(0, 100, 2, 3'b011, 1);
        wait (waiting_for_copy);
        repeat (4) @(negedge clk);
        expect_order(100, 1);
        expect_completion(100, 1, 1);
        hold_completions = 1;
        frame(1, 100, 1, 3'b001, 0);
        wait (m_completion_valid);
        // Queue an overlapping range while the first completion is held.
        frame(0, 100, 3, 3'b101, 0);
        repeat (3) @(negedge clk);
        if (records != 1 || descriptors != 0 || next_sequence != 100 || caught_up)
            $fatal(1, "A stalled completion did not isolate its successor");
        expect_order(102, 1);
        expect_completion(101, 2, 1);
        hold_completions = 0;
        drain();
        if (!caught_up) $fatal(1, "Merged ranges did not restore freshness after retirement");

        // Fully retired ranges can be repeated from either feed.
        fork
            frame(0, 100, 1, 3'b001, 0);
            frame(1, 101, 2, 3'b010, 0);
        join
        drain();

        // An integrity failure on a range already committed does not start a
        // recovery deadline, even if both feeds subsequently fall silent.
        frame(1, 100, 2, 3'b011, 1);
        repeat (GAP_WAIT_CYCLES + 2) begin
            @(negedge clk);
            if (recovery_needed || waiting_for_copy)
                $fatal(1, "Damaged duplicate started an obsolete recovery window");
        end

        // A higher sequence arrives on B first. Then repeat the inversion
        // entirely on A, so the lower sequence is in the second physical slot.
        frame(1, 104, 1, 3'b001, 0);
        wait (waiting_for_copy);
        expect_order(103, 1);
        expect_completion(103, 1, 1);
        expect_order(104, 1);
        expect_completion(104, 1, 1);
        frame(0, 103, 1, 3'b001, 0);
        drain();

        frame(0, 106, 1, 3'b001, 0);
        wait (waiting_for_copy);
        expect_order(105, 1);
        expect_completion(105, 1, 1);
        expect_order(106, 1);
        expect_completion(106, 1, 1);
        frame(0, 105, 1, 3'b001, 0);
        drain();

        // With no copy of 107 on either input, retain the first missing sequence.
        fork
            frame(0, 108, 1, 3'b001, 0);
            frame(1, 109, 1, 3'b001, 0);
        join
        wait (waiting_for_copy);
        wait (recovery_needed);
        if (waiting_cycles != GAP_WAIT_CYCLES)
            $fatal(1, "Gap deadline expired after %0d cycles", waiting_cycles);
        wait (idle);
        if (fault_code != 4 || fault_sequence != 107 || next_sequence != 107)
            $fatal(1, "Wrong terminal gap diagnostics");
        frame(0, 107, 1, 3'b001, 0);
        repeat (8) @(negedge clk);
        if (!recovery_needed || fault_code != 4 || fault_sequence != 107)
            $fatal(1, "Late input cleared a terminal fault");

        // Identical simultaneous copies produce one batch, including a trailing
        // non-Add. Exercise record backpressure and a second packet on the owner.
        configure(200);
        hold_records = 1;
        expect_order(200, 0);
        expect_completion(200, 2, 1);
        fork
            frame(0, 200, 2, 3'b001, 0);
            frame(1, 200, 2, 3'b001, 0);
        join
        wait (m_axis_tvalid);
        frame(0, 199, 1, 3'b001, 0);
        repeat (5) @(negedge clk);
        hold_records = 0;
        drain();
        if (next_sequence != 202) $fatal(1, "Unexpected final committed range");
        // A heartbeat cannot replace a damaged data copy at the same cursor.
        frame(0, 202, 1, 3'b001, 1);
        wait (waiting_for_copy);
        frame(1, 202, 0, 0, 0);
        wait (recovery_needed);
        if (waiting_cycles != GAP_WAIT_CYCLES || fault_code != 4 || fault_sequence != 202)
            $fatal(1, "Heartbeat masked an unresolved copy loss");

        // The low-sequence EOS rotates ahead of the earlier future packet in
        // the same two-slot bank. Both validated bounds must remain visible.
        configure(300);
        frame(0, 301, 1, 3'b001, 0);
        frame(0, 300, 16'hffff, 0, 0);
        wait (recovery_needed && idle);
        if (fault_code != 5 || fault_sequence != 300 || next_sequence != 300)
            $fatal(1, "EOS hid conflicting data in the second slot");

        // The other port has started a longer frame when the EOS arrives.
        // Classify the terminal boundary only after that frame's integrity is known.
        configure(400);
        fork
            frame(0, 400, 16'hffff, 0, 0);
            frame(1, 401, 2, 3'b011, 0);
            begin
                wait (s_axis_tvalid[1]);
                repeat (6) @(negedge clk);
                if (recovery_needed || cfg_ready || s_axis_tready[0] || !s_axis_tready[1])
                    $fatal(1, "EOS failed to isolate an in-flight alternate frame");
            end
        join
        wait (recovery_needed && idle);
        if (fault_code != 5 || fault_sequence != 400 || next_sequence != 400)
            $fatal(1, "In-flight alternate frame escaped the EOS boundary");

        // Hold the next checkpoint while a disarmed input frame is draining.
        // Configuration must not reinterpret its tail as a new packet.
        fork
            frame(1, 500, 2, 3'b011, 0);
            begin
                wait (s_axis_tvalid[1]);
                repeat (2) @(negedge clk);
                cfg_next_sequence = 500;
                cfg_valid = 1;
                while (!s_axis_tlast[1]) begin
                    @(posedge clk);
                    if (cfg_ready) $fatal(1, "Configuration bisected a frame");
                    @(negedge clk);
                end
                @(posedge clk);
                if (cfg_ready) $fatal(1, "Configuration consumed an old frame's TLAST");
                while (!cfg_ready) @(posedge clk);
                @(negedge clk);
                cfg_valid = 0;
            end
        join
        if (next_sequence != 500 || recovery_needed) $fatal(1, "Deferred checkpoint was lost");
        expect_completion(500, 0, 0);
        frame(1, 500, 0, 0, 0);
        drain();
        frame(0, 500, 16'hffff, 0, 0);
        wait (recovery_needed && idle);
        if (fault_code != 7 || fault_sequence != 500) $fatal(1, "Clean EOS was misclassified");

        // The six available sequence bytes decode to one when shifted into
        // an incomplete header. They cannot identify a fully retired range.
        configure(600);
        frame(0, 64'h0000000000010000, 1, 3'b001, 0, 16);
        expect_order(600, 1);
        expect_completion(600, 1, 1);
        frame(1, 600, 1, 3'b001, 0);
        wait (recovery_needed && idle);
        if (fault_code != 4 || fault_sequence != 601 || descriptors != expected_descriptors)
            $fatal(1, "A truncated header was mistaken for an old heartbeat");

        configure(650);
        frame(0, 650, 3, 3'b111, 1);
        expect_order(650, 1);
        expect_completion(650, 1, 1);
        frame(1, 650, 1, 3'b001, 0);
        wait (recovery_needed && idle);
        if (fault_code != 4 || fault_sequence != 651 || descriptors != expected_descriptors)
            $fatal(1, "A healthy prefix masked a damaged suffix");

        configure(700);
        frame(0, 702, 16'hffff, 0, 0);
        frame(1, 700, 3, 3'b111, 0);
        wait (recovery_needed && idle);
        if (fault_code != 5 || fault_sequence != 702 || next_sequence != 700)
            $fatal(1, "An overlapping packet crossed a known terminal boundary");

        // The apparent range [1,2) is already retired. An upstream abort can
        // corrupt those very header bits unless the shell certifies them.
        configure(750);
        frame(0, 1, 1, 3'b001, 0, 0, 7);
        repeat (GAP_WAIT_CYCLES + 2) @(negedge clk);
        if (recovery_needed !== !TRUST_ABORT_HEADER || caught_up !== TRUST_ABORT_HEADER ||
            (!TRUST_ABORT_HEADER && (fault_code != 4 || fault_sequence != 750)))
            $fatal(1, "An old-looking aborted frame used the wrong header trust policy");

        // First an invalid ITCH side, then TUSER on a later, non-final beat.
        // The initial parser error must not hide the transport integrity failure.
        configure(760);
        frame(1, 1, 2, 3'b011, 0, 0, 8, 1);
        repeat (GAP_WAIT_CYCLES + 2) @(negedge clk);
        if (recovery_needed !== !TRUST_ABORT_HEADER || caught_up !== TRUST_ABORT_HEADER ||
            (!TRUST_ABORT_HEADER && (fault_code != 4 || fault_sequence != 760)))
            $fatal(1, "A parser error masked the sticky upstream abort");

        // Port B hides a damaged future range behind an old heartbeat while
        // port A holds a descriptor. Retirement must never release the quote.
        configure(800);
        hold_completions = 1;
        expect_order(800, 1);
        expect_completion(800, 1, 1);
        frame(0, 800, 1, 3'b001, 0);
        wait (m_completion_valid);
        frame(1, 800, 0, 0, 0);
        frame(1, 802, 1, 3'b001, 0, 0, 6);
        hold_completions = 0;
        wait (next_sequence == 801);
        @(negedge clk);
        if (caught_up) $fatal(1, "A queued damaged copy released a stale quote");
        wait (recovery_needed && idle);
        if (fault_code != 4 || fault_sequence != 801)
            $fatal(1, "Hidden damaged range did not require repair");

        configure(850);
        frame(0, 851, 1, 3'b001, 1);
        frame(1, 850, 16'hffff, 0, 0);
        wait (recovery_needed && idle);
        if (fault_code != 5 || fault_sequence != 850)
            $fatal(1, "EOS retired ahead of a damaged packet with a trusted range");

        configure(64'hffffffffffffffff);
        frame(0, 64'hffffffffffffffff, 16'hffff, 0, 0);
        wait (recovery_needed && idle);
        if (fault_code != 7 || fault_sequence != 64'hffffffffffffffff)
            $fatal(1, "UINT64_MAX is a valid terminal boundary");
        done = 1;
    end
endmodule
