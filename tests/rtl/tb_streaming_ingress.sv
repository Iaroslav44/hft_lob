`timescale 1ns/1ps

// Exercise overlapping capture/retirement at the ready/valid boundary.
module tb_streaming_ingress;
    reg clk = 0;
    always #5 clk = !clk;
    reg rst_n = 0;
    reg [63:0] s_axis_tdata = 0;
    reg [7:0] s_axis_tkeep = 0;
    reg s_axis_tvalid = 0, s_axis_tlast = 0, s_axis_tuser = 0;
    wire s_axis_tready;
    reg cfg_valid = 0;
    wire cfg_ready;
    reg [79:0] cfg_session = 80'h4142434445464748494a;
    reg [63:0] cfg_next_sequence = 100;
    wire [63:0] m_axis_tdata;
    wire [7:0] m_axis_tkeep;
    wire m_axis_tvalid, m_axis_tlast;
    reg m_axis_tready = 1;
    wire [79:0] m_order_session;
    wire [63:0] m_order_sequence;
    wire m_order_packet_last;
    wire m_completion_valid;
    reg m_completion_ready = 0;
    wire [79:0] m_completion_session;
    wire [63:0] m_completion_first_sequence, m_completion_next_sequence;
    wire [15:0] m_completion_message_count;
    wire [31:0] m_completion_record_count;
    wire recovery_needed, duplicate_pulse, accepted_pulse, decoder_reject, idle, caught_up;
    wire [3:0] fault_code;
    wire [63:0] fault_sequence, expected_sequence;

    nexus_streaming_mold_ingress #(.MAX_PACKET_BYTES(128)) dut (.*);

    // All implementations see the first packet at the same clock edge and
    // run without record stalls. Timestamps are sampled on rising clock edges.
    reg measure_first = 1;
    wire legacy_ready, legacy_valid, legacy_complete;
    nexus_mold_ingress_with_completion #(.MAX_PACKET_BYTES(128)) legacy (
        .clk(clk), .rst_n(rst_n), .cfg_session(cfg_session),
        .cfg_valid(cfg_valid && measure_first), .cfg_next_sequence(cfg_next_sequence),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid && measure_first), .s_axis_tlast(s_axis_tlast),
        .s_axis_tuser(s_axis_tuser), .s_axis_tready(legacy_ready),
        .m_axis_tvalid(legacy_valid), .m_axis_tready(1'b1),
        .m_completion_valid(legacy_complete), .m_completion_ready(1'b1)
    );

    wire lifecycle_ready, lifecycle_valid, lifecycle_complete;
    nexus_streaming_mold_ingress #(.MAX_PACKET_BYTES(128), .EVENT_VERSION(2)) lifecycle (
        .clk(clk), .rst_n(rst_n), .cfg_session(cfg_session),
        .cfg_valid(cfg_valid && measure_first), .cfg_next_sequence(cfg_next_sequence),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid && measure_first), .s_axis_tlast(s_axis_tlast),
        .s_axis_tuser(s_axis_tuser), .s_axis_tready(lifecycle_ready),
        .m_axis_tvalid(lifecycle_valid), .m_axis_tready(1'b1),
        .m_completion_valid(lifecycle_complete), .m_completion_ready(1'b1)
    );

    integer cycle = 0, ingress_start = -1, ingress_end = -1;
    integer lifecycle_output = -1, lifecycle_commit = -1;
    integer legacy_output = -1, legacy_commit = -1, streamed_output = -1, streamed_commit = -1;
    integer records = 0, completions = 0, word_index = 0;
    reg [63:0] expected_id, expected_record_sequence;
    always @(posedge clk) begin
        cycle = cycle + 1;
        if (cycle > 1800) $fatal(1, "Streaming bank watchdog");
        if (!rst_n) word_index = 0;
        else begin
            if (measure_first && s_axis_tvalid && (!legacy_ready || !lifecycle_ready || !s_axis_tready))
                $fatal(1, "First packet encountered an input stall");
            if (measure_first && s_axis_tvalid && ingress_start < 0) ingress_start = cycle;
            if (measure_first && s_axis_tvalid && s_axis_tlast) ingress_end = cycle;
            if (legacy_valid && legacy_output < 0) legacy_output = cycle;
            if (legacy_complete && legacy_commit < 0) legacy_commit = cycle;
            if (lifecycle_valid && lifecycle_output < 0) lifecycle_output = cycle;
            if (lifecycle_complete && lifecycle_commit < 0) lifecycle_commit = cycle;
            if (m_axis_tvalid && streamed_output < 0) streamed_output = cycle;
            if (m_completion_valid && streamed_commit < 0) streamed_commit = cycle;
            if (m_axis_tvalid && m_axis_tready) begin
                if (m_axis_tkeep !== 8'hff || m_axis_tlast !== (word_index == 3) ||
                    m_order_session !== cfg_session || m_order_sequence !== expected_record_sequence ||
                    m_order_packet_last !== 1'b0)
                    $fatal(1, "Incorrect record framing or Mold offset");
                case (word_index)
                    0: if (m_axis_tdata !== expected_id) $fatal(1, "Wrong order ID");
                    1: if (m_axis_tdata !== 64'h123456789abc) $fatal(1, "Wrong timestamp");
                    2: if (m_axis_tdata !== 64'h00000063000000fa) $fatal(1, "Wrong shares or price");
                    3: if (m_axis_tdata !== 64'h00010007) $fatal(1, "Wrong side or locate");
                endcase
                if (word_index == 3) records = records + 1;
                word_index = (word_index + 1) % 4;
            end
            if (m_completion_valid && m_completion_ready) completions = completions + 1;
        end
    end

    task automatic configure(input [63:0] first);
        @(negedge clk);
        cfg_next_sequence = first;
        cfg_valid = 1;
        @(posedge clk);
        if (!cfg_ready) $fatal(1, "Checkpoint refused");
        @(negedge clk);
        cfg_valid = 0;
    endtask

    task automatic send_frame(input [63:0] first, input [63:0] id, input bad_last);
        reg [7:0] packet [0:71];
        reg [47:0] timestamp_value;
        integer i, lane;
        begin
            timestamp_value = 48'h123456789abc;
            for (i = 0; i < 72; i = i + 1) packet[i] = 0;
            for (i = 0; i < 10; i = i + 1) packet[i] = cfg_session[(9-i)*8 +: 8];
            for (i = 0; i < 8; i = i + 1) packet[10+i] = first[(7-i)*8 +: 8];
            packet[19] = 2;
            packet[21] = 36;
            packet[22] = "A";
            packet[24] = 7;
            for (i = 0; i < 6; i = i + 1) packet[27+i] = timestamp_value[(5-i)*8 +: 8];
            for (i = 0; i < 8; i = i + 1) packet[33+i] = id[(7-i)*8 +: 8];
            packet[41] = "B";
            packet[45] = 99;
            packet[57] = 250;
            packet[59] = 12;
            packet[60] = "S";
            packet[71] = "O";
            @(negedge clk);
            for (i = 0; i < 72; i = i + 8) begin
                for (lane = 0; lane < 8; lane = lane + 1)
                    s_axis_tdata[lane*8 +: 8] = packet[i+lane];
                s_axis_tkeep = 8'hff;
                s_axis_tvalid = 1;
                s_axis_tlast = i == 64;
                s_axis_tuser = s_axis_tlast && bad_last;
                @(posedge clk);
                while (!s_axis_tready) @(posedge clk);
                @(negedge clk);
            end
            s_axis_tvalid = 0;
            s_axis_tuser = 0;
        end
    endtask

    task automatic wait_descriptor(input [63:0] first);
        while (!m_completion_valid) @(negedge clk);
        if (m_completion_session !== cfg_session || m_completion_first_sequence !== first ||
            m_completion_next_sequence !== first + 2 || m_completion_message_count !== 2 ||
            m_completion_record_count !== 1 || idle || cfg_ready)
            $fatal(1, "Bad or reordered completion");
    endtask

    task automatic retire;
        m_completion_ready = 1;
        @(posedge clk);
        @(negedge clk);
        m_completion_ready = 0;
    endtask

    initial begin
        repeat (3) @(negedge clk);
        rst_n = 1;
        configure(100);
        expected_record_sequence = 100;
        expected_id = 1;
        send_frame(100, 1, 0);
        measure_first = 0;
        wait_descriptor(100);
        if (!s_axis_tready) $fatal(1, "Free bank unavailable with held completion");
        send_frame(102, 2, 0);
        repeat (4) @(negedge clk);
        wait_descriptor(100);
        if (s_axis_tready || expected_sequence != 102 || records != 1 || completions != 0)
            $fatal(1, "Full banks failed to isolate the second packet");
        wait (legacy_commit >= 0);
        @(negedge clk);
        if (ingress_end < 0 || streamed_output <= ingress_end || streamed_commit <= streamed_output ||
            legacy_output <= streamed_output || legacy_commit <= streamed_commit)
            $fatal(1, "Streaming path did not eliminate post-frame replay latency");
        $display("Cycles from accepted input TLAST: legacy record %0d, completion %0d; streaming record %0d, completion %0d",
                 legacy_output-ingress_end, legacy_commit-ingress_end,
                 streamed_output-ingress_end, streamed_commit-ingress_end);
        if (lifecycle_output <= ingress_end || lifecycle_commit-lifecycle_output != 5)
            $fatal(1, "Lifecycle descriptor preceded its five record transfers");
        $display("V2 cycles to first record/completion from first input beat %0d/%0d, from TLAST %0d/%0d",
                 lifecycle_output-ingress_start, lifecycle_commit-ingress_start,
                 lifecycle_output-ingress_end, lifecycle_commit-ingress_end);
        expected_id = 2;
        expected_record_sequence = 102;
        retire();
        if (caught_up) $fatal(1, "Retiring one of two buffered packets marked the older cursor current");
        wait_descriptor(102);
        retire();
        if (!caught_up) $fatal(1, "Retirement of the final buffered packet did not release the book");

        send_frame(104, 3, 1);
        wait (recovery_needed && idle);
        if (records != 2 || completions != 2 || expected_sequence != 104 ||
            fault_code != 2 || fault_sequence != 104)
            $fatal(1, "Late frame fault published a speculative record");

        configure(104);
        m_axis_tready = 0;
        send_frame(104, 3, 0);
        send_frame(106, 4, 0);
        if (!m_axis_tvalid || s_axis_tready) $fatal(1, "Expected stalled data and two occupied banks");
        rst_n = 0;
        #1;
        if (m_axis_tvalid || m_completion_valid || s_axis_tready) $fatal(1, "Reset leaked old output");
        @(negedge clk);
        rst_n = 1;
        configure(800);
        expected_record_sequence = 800;
        expected_id = 7;
        m_axis_tready = 1;
        send_frame(800, 7, 0);
        wait_descriptor(800);
        retire();
        if (records != 3 || completions != 3) $fatal(1, "Reset preserved an obsolete bank");
        $display("RTL_TEST_PASS: tb_streaming_ingress");
        $finish;
    end
endmodule
