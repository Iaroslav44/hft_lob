`timescale 1ns/1ps

// Completion retirement, independent stalls, zero-record packets and reset aborts.
module tb_completion;
    reg clk = 0;
    always #5 clk = !clk;
    reg rst_n = 0;
    reg [63:0] s_axis_tdata = 0;
    reg [7:0] s_axis_tkeep = 0;
    reg s_axis_tvalid = 0, s_axis_tlast = 0, s_axis_tuser = 0;
    wire s_axis_tready;
    reg cfg_valid = 0;
    wire cfg_ready;
    reg [79:0] cfg_session = 0;
    reg [63:0] cfg_next_sequence = 0;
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
    wire recovery_needed, duplicate_pulse, accepted_pulse, decoder_reject, idle;
    wire [3:0] fault_code;
    wire [63:0] fault_sequence, expected_sequence;
    nexus_mold_ingress_with_completion dut (.*);


    reg [7:0] packet [0:127];
    integer packet_bytes, records = 0, completions = 0, words = 0, cycles = 0;
    integer before_records, before_completions;
    reg held = 0;
    reg [255:0] previous;
    wire [255:0] descriptor = {m_completion_session, m_completion_message_count,
        m_completion_record_count, m_completion_first_sequence, m_completion_next_sequence};

    always @(posedge clk) begin
        cycles = cycles + 1;
        if (cycles > 30000) $fatal(1, "Completion regression watchdog");
        if (!rst_n) begin
            words = 0;
            held = 0;
        end else begin
            if (held && (!m_completion_valid || previous !== descriptor))
                $fatal(1, "Held completion changed");
            held = m_completion_valid && !m_completion_ready;
            previous = descriptor;
            if (m_axis_tvalid && m_axis_tready) begin
                if (m_axis_tkeep !== 8'hff || m_axis_tlast != (words == 3))
                    $fatal(1, "Incorrect order record framing");
                if (m_axis_tlast) begin
                    records = records + 1;
                    words = 0;
                end else words = words + 1;
            end
            if (m_completion_valid) begin
                if (m_axis_tvalid || words != 0 || cfg_ready || idle || s_axis_tready)
                    $fatal(1, "Completion overtook records or released ownership");
                if (m_completion_ready) completions = completions + 1;
            end
        end
    end

    task automatic reset_core;
        begin
            @(negedge clk);
            rst_n = 0;
            s_axis_tvalid = 0;
            cfg_valid = 0;
            m_axis_tready = 0;
            m_completion_ready = 0;
            #1;
            if (m_completion_valid || m_axis_tvalid || s_axis_tready || cfg_ready)
                $fatal(1, "Reset did not suppress stream handshakes");
            repeat (3) @(negedge clk);
            rst_n = 1;
            @(negedge clk);
            if (!recovery_needed || !idle) $fatal(1, "Reset did not require checkpoint recovery");
        end
    endtask

    task automatic configure(input [63:0] packet_sequence);
        begin
            @(negedge clk);
            cfg_session = 80'h4142434445464748494a;
            cfg_next_sequence = packet_sequence;
            cfg_valid = 1;
            @(posedge clk);
            if (!cfg_ready) $fatal(1, "Expected idle checkpoint acceptance");
            @(negedge clk);
            cfg_valid = 0;
        end
    endtask

    // Modes: heartbeat, non-A plus empty, two A, A then non-A, invalid second A.
    task automatic prepare(input [63:0] packet_sequence, input integer mode);
        integer k, base;
        begin
            for (k = 0; k < 128; k = k + 1) packet[k] = 0;
            for (k = 0; k < 10; k = k + 1) packet[k] = 8'h41 + k;
            for (k = 0; k < 8; k = k + 1) packet[10+k] = packet_sequence[(7-k)*8 +: 8];
            packet[19] = mode == 0 ? 0 : 2;
            if (mode == 0) packet_bytes = 20;
            else if (mode == 1) begin
                packet[21] = 12;
                packet[22] = 8'h53;
                packet[33] = "O";
                packet_bytes = 36;
            end else begin
                for (k = 0; k < (mode == 3 ? 1 : 2); k = k + 1) begin
                    base = 20 + 38*k;
                    packet[base+1] = 36;
                    packet[base+2] = 8'h41;
                    packet[base+4] = 1;
                    packet[base+20] = k+1;
                    packet[base+21] = 8'h42;
                    packet[base+25] = 1;
                    packet[base+37] = 100;
                end
                packet_bytes = 96;
                if (mode == 3) begin
                    packet[59] = 12;
                    packet[60] = 8'h53;
                    packet[71] = "O";
                    packet_bytes = 72;
                end
                if (mode == 4) packet[83] = 0;
            end
        end
    endtask

    task automatic send_packet;
        integer offset, lane;
        begin
            for (offset = 0; offset < packet_bytes; offset = offset + 8) begin
                @(negedge clk);
                s_axis_tdata = 0;
                s_axis_tkeep = 0;
                for (lane = 0; lane < 8 && offset + lane < packet_bytes; lane = lane + 1) begin
                    s_axis_tdata[lane*8 +: 8] = packet[offset+lane];
                    s_axis_tkeep[lane] = 1;
                end
                s_axis_tlast = offset + 8 >= packet_bytes;
                s_axis_tvalid = 1;
                @(posedge clk);
                while (!s_axis_tready) @(posedge clk);
                @(negedge clk);
                s_axis_tvalid = 0;
            end
        end
    endtask

    task automatic wait_completion(input [63:0] first, input [15:0] count,
                                    input [31:0] emitted);
        begin
            while (!m_completion_valid) @(negedge clk);
            if (m_completion_session !== 80'h4142434445464748494a ||
                m_completion_first_sequence !== first ||
                m_completion_next_sequence !== first + count ||
                m_completion_message_count !== count || m_completion_record_count !== emitted)
                $fatal(1, "Incorrect packet completion fields");
        end
    endtask

    task automatic acknowledge;
        begin
            @(negedge clk);
            cfg_valid = 0;
            m_completion_ready = 1;
            @(negedge clk);
            m_completion_ready = 0;
            if (!idle || m_completion_valid) $fatal(1, "Completion was not retired");
        end
    endtask

    initial begin
        reset_core();
        configure(100);
        prepare(100, 3);
        send_packet();
        while (!m_axis_tvalid) @(negedge clk);
        m_axis_tready = 1;
        repeat (3) @(negedge clk);
        m_axis_tready = 0;
        if (!m_axis_tvalid || !m_axis_tlast) $fatal(1, "Expected final order beat stall");
        cfg_valid = 1;
        cfg_next_sequence = 900;
        repeat (8) begin
            @(negedge clk);
            if (m_completion_valid || cfg_ready) $fatal(1, "Unaccepted final beat was committed");
        end
        cfg_valid = 0;
        m_axis_tready = 1;
        wait_completion(100, 2, 1);
        cfg_valid = 1;
        repeat (8) begin
            @(negedge clk);
            if (cfg_ready || s_axis_tready || idle) $fatal(1, "Held completion released its packet");
        end
        acknowledge();

        prepare(102, 1);
        send_packet();
        wait_completion(102, 2, 0);
        acknowledge();
        prepare(104, 0);
        send_packet();
        wait_completion(104, 0, 0);
        acknowledge();
        before_completions = completions;
        prepare(102, 1);
        send_packet();
        repeat (10) @(negedge clk);
        if (!idle || recovery_needed || m_completion_valid || completions != before_completions)
            $fatal(1, "Duplicate generated a completion");

        // A reset discards even an already offered but unaccepted completion.
        prepare(104, 2);
        send_packet();
        wait_completion(104, 2, 2);
        before_completions = completions;
        reset_core();
        if (completions != before_completions) $fatal(1, "Reset published a stale completion");
        configure(104);
        m_axis_tready = 1;
        prepare(104, 2);
        send_packet();
        wait_completion(104, 2, 2);
        acknowledge();

        // A partial record is not a completed DMA payload and must be discarded.
        m_axis_tready = 0;
        prepare(106, 2);
        send_packet();
        while (!m_axis_tvalid) @(negedge clk);
        m_axis_tready = 1;
        repeat (2) @(negedge clk);
        m_axis_tready = 0;
        before_completions = completions;
        reset_core();
        configure(106);
        m_axis_tready = 1;
        prepare(106, 1);
        send_packet();
        wait_completion(106, 2, 0);
        acknowledge();
        if (completions != before_completions + 1) $fatal(1, "Partial record survived reset");

        before_records = records;
        before_completions = completions;
        prepare(108, 4);
        send_packet();
        repeat (20) @(negedge clk);
        if (!idle || !recovery_needed || fault_code != 2 ||
            records != before_records || completions != before_completions || m_completion_valid)
            $fatal(1, "Malformed later A escaped quarantine");
        configure(108);
        prepare(108, 3);
        packet[59] = 11;
        packet_bytes = 71;
        send_packet();
        repeat (20) @(negedge clk);
        if (!idle || !recovery_needed || fault_code != 2 || expected_sequence != 108 ||
            records != before_records || completions != before_completions || m_completion_valid)
            $fatal(1, "Truncated System Event committed an earlier order");
        configure(0);
        if (!recovery_needed || fault_code != 2 || expected_sequence != 108)
            $fatal(1, "Zero checkpoint replaced the last admission cursor");
        for (integer kind = 0; kind < 3; kind = kind + 1) begin
            configure(150);
            prepare(0, kind == 0 ? 2 : 0);
            if (kind == 2) {packet[18], packet[19]} = 16'hffff;
            send_packet();
            if (!dut.packet_valid || dut.packet_error !== 4'd7)
                $fatal(1, "Packet buffer accepted a zero sequence, kind %0d", kind);
            wait (recovery_needed);
            if (fault_code != 2 || fault_sequence != 0 || expected_sequence != 150)
                $fatal(1, "Zero sequence advanced the session, kind %0d", kind);
        end

        configure(150);
        prepare(150, 2);
        m_axis_tready = 0;
        send_packet();
        wait (dut.completion_pending);
        @(negedge clk);
        // Model an internal decoder disagreement after packet admission.
        force dut.decoder_reject = 1'b1;
        @(negedge clk);
        release dut.decoder_reject;
        repeat (3) @(negedge clk);
        if (!recovery_needed || fault_code != 8 || fault_sequence != 150 ||
            m_completion_valid || idle || cfg_ready || s_axis_tready)
            $fatal(1, "Decoder fault was lost after its diagnostic pulse");

        // All blocks must observe the same reset even between rising clock edges.
        #1 rst_n = 0;
        #2 rst_n = 1;
        #1;
        if (!recovery_needed || fault_code != 1 || expected_sequence != 0 ||
            !idle || m_axis_tvalid || m_completion_valid)
            $fatal(1, "Session survived an asynchronous reset of the packet pipeline");
        $display("RTL_TEST_PASS: tb_completion");
        $finish;
    end
endmodule
