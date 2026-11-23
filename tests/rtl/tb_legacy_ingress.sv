`timescale 1ns/1ps

// Exercise the original positional port ABI with no completion signal present.
module tb_legacy_ingress;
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
    reg m_axis_tready = 0;
    wire [79:0] m_order_session;
    wire [63:0] m_order_sequence;
    wire m_order_packet_last;
    wire recovery_needed;
    wire [3:0] fault_code;
    wire [63:0] fault_sequence, expected_sequence;
    wire duplicate_pulse, accepted_pulse, decoder_reject, idle;

    nexus_mold_ingress dut (
        clk, rst_n, s_axis_tdata, s_axis_tkeep, s_axis_tvalid, s_axis_tlast, s_axis_tuser,
        s_axis_tready, cfg_valid, cfg_ready, cfg_session, cfg_next_sequence,
        m_axis_tdata, m_axis_tkeep, m_axis_tvalid, m_axis_tlast, m_axis_tready,
        m_order_session, m_order_sequence, m_order_packet_last, recovery_needed,
        fault_code, fault_sequence, expected_sequence, duplicate_pulse, accepted_pulse,
        decoder_reject, idle
    );

    reg [7:0] packet [0:57];
    integer cycles = 0, records = 0, words = 0;
    integer order_number, offset, lane, k;
    reg [63:0] packet_sequence;

    always @(negedge clk) m_axis_tready = rst_n && cycles % 5 != 0;
    always @(posedge clk) begin
        cycles = cycles + 1;
        if (cycles > 10000) $fatal(1, "Legacy ingress stalled without completion input");
        if (rst_n) begin
            if (decoder_reject) $fatal(1, "Legacy ingress rejected a valid record");
            if (m_axis_tvalid && m_axis_tready) begin
                if (m_axis_tkeep !== 8'hff || m_axis_tlast != (words == 3) ||
                    m_order_session !== cfg_session || m_order_sequence != 100 + records ||
                    !m_order_packet_last)
                    $fatal(1, "Legacy output framing or metadata changed");
                case (words)
                    0: if (m_axis_tdata != records + 1) $fatal(1, "Legacy order ID mismatch");
                    1: if (m_axis_tdata != 0) $fatal(1, "Legacy timestamp mismatch");
                    2: if (m_axis_tdata != {32'd1, 32'd100}) $fatal(1, "Legacy quantity/price mismatch");
                    3: if (m_axis_tdata != 64'h0000000000010001) $fatal(1, "Legacy side/locate mismatch");
                endcase
                if (m_axis_tlast) begin
                    records = records + 1;
                    words = 0;
                end else words = words + 1;
            end
        end
    end

    initial begin
        repeat (3) @(negedge clk);
        rst_n = 1;
        cfg_valid = 1;
        @(posedge clk);
        if (!cfg_ready) $fatal(1, "Legacy initial checkpoint not accepted");
        @(negedge clk);
        cfg_valid = 0;
        for (order_number = 1; order_number <= 2; order_number = order_number + 1) begin
            for (k = 0; k < 58; k = k + 1) packet[k] = 0;
            for (k = 0; k < 10; k = k + 1) packet[k] = 8'h41 + k;
            packet_sequence = 99 + order_number;
            for (k = 0; k < 8; k = k + 1) packet[10+k] = packet_sequence[(7-k)*8 +: 8];
            packet[19] = 1;
            packet[21] = 36;
            packet[22] = 8'h41;
            packet[24] = 1;
            packet[40] = order_number;
            packet[41] = 8'h42;
            packet[45] = 1;
            packet[57] = 100;
            // The second packet is offered immediately, without waiting for
            // output retirement or observing any completion-specific signal.
            for (offset = 0; offset < 58; offset = offset + 8) begin
                @(negedge clk);
                s_axis_tdata = 0;
                s_axis_tkeep = 0;
                for (lane = 0; lane < 8 && offset + lane < 58; lane = lane + 1) begin
                    s_axis_tdata[lane*8 +: 8] = packet[offset+lane];
                    s_axis_tkeep[lane] = 1;
                end
                s_axis_tlast = offset + 8 >= 58;
                s_axis_tvalid = 1;
                @(posedge clk);
                while (!s_axis_tready) @(posedge clk);
                @(negedge clk);
                s_axis_tvalid = 0;
            end
        end
        repeat (3) @(negedge clk);
        while (!idle) @(negedge clk);
        if (records != 2 || words != 0 || recovery_needed || expected_sequence != 102)
            $fatal(1, "Legacy two-packet stream did not complete");
        $display("RTL_TEST_PASS: tb_legacy_ingress");
        $finish;
    end
endmodule
