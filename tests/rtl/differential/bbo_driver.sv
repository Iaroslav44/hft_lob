`timescale 1ns/1ps

// The schedule selects the A/B lane and sink readiness. Frame bytes come from
// the accompanying length-prefixed Mold capture, exactly as on the host.
module bbo_driver #(parameter bit SPARSE = 0);
    localparam MAX_BYTES = 512;
    reg clk = 0, rst_n = 0;
    always #5 clk = !clk;
    reg [127:0] s_axis_tdata = 0;
    reg [15:0] s_axis_tkeep = 0;
    reg [1:0] s_axis_tvalid = 0, s_axis_tlast = 0, s_axis_tuser = 0;
    wire [1:0] s_axis_tready;
    reg cfg_valid = 0, cfg_empty_baseline = 1;
    reg [79:0] cfg_session = "DEMO000001";
    reg [63:0] cfg_next_sequence = 1;
    reg [15:0] cfg_stock_locate = 1;
    reg [31:0] cfg_price_base = SPARSE ? 0 : 100;
    wire cfg_ready, recovery_needed, caught_up, waiting_for_copy;
    wire [63:0] next_sequence, fault_sequence;
    wire [3:0] book_fault, fault_code;
    reg m_bbo_ready = 1;
    wire m_bbo_valid, m_bbo_current, m_bbo_bid_valid, m_bbo_ask_valid;
    wire [79:0] m_bbo_session;
    wire [63:0] m_bbo_next_sequence, m_bbo_bid_qty, m_bbo_ask_qty;
    wire [31:0] m_bbo_bid_price, m_bbo_ask_price;
    wire [15:0] m_bbo_stock_locate;

    nexus_ab_book_top #(.MAX_PACKET_BYTES(MAX_BYTES), .GAP_WAIT_CYCLES(256),
                        .ORDER_BITS(SPARSE ? 12 : 7), .PRICE_BITS(8), .SPARSE(SPARSE)) dut (
        .clk(clk), .rst_n(rst_n), .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid), .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .s_axis_tready(s_axis_tready), .cfg_valid(cfg_valid), .cfg_ready(cfg_ready),
        .cfg_empty_baseline(cfg_empty_baseline), .cfg_session(cfg_session),
        .cfg_next_sequence(cfg_next_sequence), .cfg_stock_locate(cfg_stock_locate),
        .cfg_price_base(cfg_price_base), .recovery_needed(recovery_needed),
        .waiting_for_copy(waiting_for_copy), .caught_up(caught_up), .next_sequence(next_sequence),
        .book_fault(book_fault), .fault_code(fault_code), .fault_sequence(fault_sequence),
        .m_bbo_valid(m_bbo_valid), .m_bbo_ready(m_bbo_ready),
        .m_bbo_current(m_bbo_current), .m_bbo_session(m_bbo_session),
        .m_bbo_stock_locate(m_bbo_stock_locate), .m_bbo_next_sequence(m_bbo_next_sequence),
        .m_bbo_bid_valid(m_bbo_bid_valid), .m_bbo_ask_valid(m_bbo_ask_valid),
        .m_bbo_bid_price(m_bbo_bid_price), .m_bbo_ask_price(m_bbo_ask_price),
        .m_bbo_bid_qty(m_bbo_bid_qty), .m_bbo_ask_qty(m_bbo_ask_qty)
    );

    integer input_fd, schedule_fd, trace_fd;
    integer cycle = 0, transferred = 0, frames = 0;
    reg stalled = 0;
    wire [353:0] snapshot = {m_bbo_session, m_bbo_stock_locate, m_bbo_next_sequence,
        m_bbo_bid_valid, m_bbo_bid_price, m_bbo_bid_qty, m_bbo_ask_valid, m_bbo_ask_price, m_bbo_ask_qty};
    reg [353:0] previous;
    always @(posedge clk) begin
        cycle = cycle + 1;
        if (cycle > 100000) $fatal(1, "Schedule watchdog at frame %0d, cursor %0d", frames, next_sequence);
        if (!rst_n) stalled = 0;
        else begin
            if (stalled && (m_bbo_valid !== 1'b1 || snapshot !== previous))
                $fatal(1, "Quote changed while stalled");
            if (m_bbo_current !== (m_bbo_valid && caught_up && next_sequence == m_bbo_next_sequence))
                $fatal(1, "Invalid quote freshness at cycle %0d", cycle);
            if (m_bbo_valid && !stalled)
                $fdisplay(trace_fd, "offer %0d %0d", m_bbo_next_sequence, cycle);
            if (m_bbo_valid && m_bbo_ready) begin
                $fdisplay(trace_fd, "bbo %020h %0d %0d %b %0d %0d %b %0d %0d %b",
                          m_bbo_session, m_bbo_stock_locate, m_bbo_next_sequence,
                          m_bbo_bid_valid, m_bbo_bid_price, m_bbo_bid_qty,
                          m_bbo_ask_valid, m_bbo_ask_price, m_bbo_ask_qty, m_bbo_current);
                transferred = transferred + 1;
            end
            stalled = m_bbo_valid && !m_bbo_ready;
            previous = snapshot;
        end
    end

    reg [7:0] frame [0:MAX_BYTES-1];
    task automatic send_frame(input integer port);
        integer bytes, value, i, j;
        begin
            bytes = 0;
            for (i = 0; i < 4; i = i + 1) begin
                value = $fgetc(input_fd);
                if (value < 0) $fatal(1, "Missing frame length");
                bytes = (bytes << 8) | value;
            end
            if (bytes < 1 || bytes > MAX_BYTES) $fatal(1, "Invalid frame length");
            for (i = 0; i < bytes; i = i + 1) begin
                value = $fgetc(input_fd);
                if (value < 0) $fatal(1, "Truncated frame");
                frame[i] = value[7:0];
            end
            for (i = 0; i < bytes; i = i + 8) begin
                s_axis_tvalid[port] = 1;
                s_axis_tlast[port] = i + 8 >= bytes;
                s_axis_tkeep = 0;
                s_axis_tdata = 0;
                for (j = 0; j < 8 && i+j < bytes; j = j + 1) begin
                    s_axis_tkeep[8*port+j] = 1;
                    s_axis_tdata[64*port+8*j +: 8] = frame[i+j];
                end
                @(posedge clk);
                while (!s_axis_tready[port]) @(posedge clk);
                // Trace the sampled edge after the clock monitor updates its counter.
                @(negedge clk);
                if (i == 0) $fdisplay(trace_fd, "first %0d %0d", frames, cycle);
                if (i + 8 >= bytes) $fdisplay(trace_fd, "last %0d %0d", frames, cycle);
            end
            s_axis_tvalid = 0;
            s_axis_tlast = 0;
            frames = frames + 1;
        end
    endtask

    string input_path, schedule_path, trace_path;
    reg [95:0] op;
    reg [79:0] arg;
    integer scanned;
    initial begin
        if (!$value$plusargs("CAPTURE=%s", input_path) || !$value$plusargs("SCHEDULE=%s", schedule_path)
            || !$value$plusargs("TRACE=%s", trace_path)) $fatal(1, "Missing capture, schedule or trace");
        input_fd = $fopen(input_path, "rb");
        schedule_fd = $fopen(schedule_path, "r");
        trace_fd = $fopen(trace_path, "w");
        if (!input_fd || !schedule_fd || !trace_fd) $fatal(1, "Cannot open fixture or trace");
        repeat (3) @(negedge clk);
        rst_n = 1;
        @(negedge clk);
        scanned = $fscanf(schedule_fd, "%s %d", op, arg);
        while (scanned == 2) begin
            case (op)
                "config": begin
                    cfg_next_sequence = arg[63:0];
                    cfg_valid = 1;
                    @(posedge clk);
                    while (!cfg_ready) @(posedge clk);
                    @(negedge clk);
                    cfg_valid = 0;
                end
                "packet": send_frame(arg[0]);
                "ready": m_bbo_ready = arg[0];
                "baseline": cfg_empty_baseline = arg[0];
                "session": cfg_session = arg;
                "reset_at": begin
                    // Interrupt the selected event after the book accepts it.
                    do @(posedge clk); while (!(dut.record_valid && dut.record_ready &&
                                                dut.record_sequence == arg));
                    @(negedge clk);
                    if (dut.book_idle !== 0 || m_bbo_valid !== 1 || m_bbo_ready !== 0)
                        $fatal(1, "Reset did not interrupt a busy book and a held quote");
                    rst_n = 0;
                    #1;
                    if (m_bbo_valid !== 0 || m_bbo_current !== 0 || next_sequence !== 0 ||
                        s_axis_tready !== 0)
                        $fatal(1, "Reset did not discard the in-flight state");
                    repeat (2) @(negedge clk);
                    rst_n = 1;
                end
                "unarmed": begin
                    repeat (8) @(negedge clk);
                    if (fault_code !== arg[3:0] || recovery_needed !== 1 || caught_up !== 0 ||
                        next_sequence !== 0 || m_bbo_valid !== 0)
                        $fatal(1, "Book accepted data without a trusted checkpoint");
                end
                "drain": while (transferred < arg) @(negedge clk);
                "settle": begin
                    repeat (12) @(negedge clk);
                    while (!caught_up) @(negedge clk);
                    if (next_sequence !== arg || recovery_needed !== 0) $fatal(1, "Wrong settled cursor");
                end
                "gap": begin
                    while (!waiting_for_copy) @(negedge clk);
                    repeat (3) @(negedge clk);
                    if (caught_up !== 0 || m_bbo_valid !== 0 || next_sequence !== arg)
                        $fatal(1, "Missing copy exposed an uncommitted quote");
                end
                "hold": begin
                    while (!m_bbo_valid) @(negedge clk);
                    repeat (8) @(negedge clk);
                    if (m_bbo_ready || m_bbo_next_sequence !== arg || cfg_ready !== 0)
                        $fatal(1, "Snapshot did not survive output stall");
                end
                "pending": begin
                    while (!(dut.completion_valid && dut.book_idle)) @(negedge clk);
                    if (dut.completion_ready !== 0 || dut.completion_next !== arg)
                        $fatal(1, "Expected a held packet completion");
                end
                "conflict": begin
                    if (recovery_needed !== 1 || caught_up !== 0 || book_fault !== 0 ||
                        fault_code !== 5 || fault_sequence !== arg)
                        $fatal(1, "Terminal conflict was hidden by a held completion");
                    // Drain the conflicting packet while the earlier quote is still stalled.
                    while (!dut.ingress_idle) @(negedge clk);
                    if (dut.ingress.next_sequence !== next_sequence || fault_code !== 5 ||
                        fault_sequence !== arg || recovery_needed !== 1)
                        $fatal(1, "Conflicting retirement advanced the ingress cursor or lost the fault");
                end
                "fresh": if (m_bbo_valid !== 1 || m_bbo_current !== arg[0])
                    $fatal(1, "Wrong freshness on held quote");
                "fault_at": begin
                    while (!recovery_needed) @(negedge clk);
                    if (book_fault !== 1 || fault_sequence !== arg)
                        $fatal(1, "Wrong failing event sequence");
                end
                "orders_full", "levels_full": begin
                    while (!recovery_needed) @(negedge clk);
                    repeat (10) @(negedge clk);
                    if (book_fault !== (op == "orders_full" ? 4'd2 : 4'd4) ||
                        fault_sequence !== arg || next_sequence !== arg ||
                        caught_up !== 0 || m_bbo_valid !== 0)
                        $fatal(1, "Book capacity fault changed the committed cursor or quote");
                end
                "fault": begin
                    while (!recovery_needed) @(negedge clk);
                    repeat (10) @(negedge clk);
                    if (book_fault !== 1 || next_sequence !== arg || caught_up !== 0 || m_bbo_valid !== 0)
                        $fatal(1, "Invalid packet changed published state or cleared its fault");
                end
                default: $fatal(1, "Unknown operation %s", op);
            endcase
            scanned = $fscanf(schedule_fd, "%s %d", op, arg);
        end
        if (!$feof(schedule_fd) || scanned == 1 || $fgetc(input_fd) != -1)
            $fatal(1, "Incomplete schedule or unused frames");
        repeat (25) @(negedge clk);
        if (m_bbo_valid) $fatal(1, "Undrained quote");
        $fclose(trace_fd);
        $fclose(schedule_fd);
        $fclose(input_fd);
        $display("BBO_DRIVER_PASS frames=%0d snapshots=%0d", frames, transferred);
        $finish;
    end
endmodule
