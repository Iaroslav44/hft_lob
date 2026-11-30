`timescale 1ns/1ps

// Two independently framed UDP streams in one clock domain, port A in the low
// lanes. Each port can hold two packets. Only retired message ranges advance
// the shared checkpoint. The shell supplies integrity markers and lossless CDC.
module nexus_ab_mold_ingress #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter integer GAP_WAIT_CYCLES = 256,
    // Enable only when the upstream shell independently verifies the Mold header.
    parameter bit TRUST_ABORT_HEADER = 0,
    parameter integer EVENT_VERSION = 1,
    parameter bit PARALLEL_RECORD = 0,
    localparam integer RECORD_BITS = EVENT_VERSION == 2 ? 320 : 256,
    localparam integer OUTPUT_BITS = PARALLEL_RECORD ? RECORD_BITS : 64
) (
    input wire clk, rst_n,
    input wire [127:0] s_axis_tdata,
    input wire [15:0] s_axis_tkeep,
    input wire [1:0] s_axis_tvalid, s_axis_tlast, s_axis_tuser,
    output wire [1:0] s_axis_tready,
    input wire cfg_valid,
    output wire cfg_ready,
    input wire [79:0] cfg_session,
    input wire [63:0] cfg_next_sequence,
    output wire [OUTPUT_BITS-1:0] m_axis_tdata,
    output wire [OUTPUT_BITS/8-1:0] m_axis_tkeep,
    output wire m_axis_tvalid, m_axis_tlast,
    input wire m_axis_tready,
    output wire [79:0] m_order_session,
    output wire [63:0] m_order_sequence,
    output wire m_order_packet_last,
    output wire m_completion_valid,
    input wire m_completion_ready,
    output wire [79:0] m_completion_session,
    output wire [63:0] m_completion_first_sequence, m_completion_next_sequence,
    output wire [15:0] m_completion_message_count,
    output wire [31:0] m_completion_record_count,
    output wire recovery_needed, waiting_for_copy, caught_up, idle,
    output wire [3:0] fault_code,
    output wire [63:0] fault_sequence,
    output reg [63:0] next_sequence
);
    localparam integer TIMER_BITS = GAP_WAIT_CYCLES > 1 ? $clog2(GAP_WAIT_CYCLES) : 1;
    if (GAP_WAIT_CYCLES < 1) initial $fatal(1, "GAP_WAIT_CYCLES must be positive");

    localparam [3:0] FAULT_UNCONFIGURED = 1, FAULT_MALFORMED = 2, FAULT_GAP = 4,
                     FAULT_OVERLAP = 5, FAULT_SESSION_END = 7;
    reg armed, owner, suspect, unknown_loss;
    reg [3:0] latched_fault;
    reg [63:0] latched_fault_sequence;
    reg [1:0] end_seen;
    wire [1:0] frame_active, ingress_enable;
    reg [63:0] observed_end [0:1], terminal_limit [0:1], damaged_end [0:1];
    reg [79:0] session;
    reg [TIMER_BITS-1:0] wait_cycles;
    wire [1:0] available, bank_idle, valid, bad, old, ahead, covers, heartbeat, end_marker;
    wire [1:0] unbounded_copy;
    wire [1:0] arriving_repair, arriving_end, buffered_repair;
    wire [79:0] pkt_session [0:1];
    wire [63:0] seq [0:1];
    wire [15:0] count [0:1], records [0:1], offset [0:1];
    wire [3:0] error_code [0:1];
    wire [RECORD_BITS-1:0] data [0:1];
    wire ready, retired, record_read;
    wire [15:0] record_index;
    wire decide = armed && ready;
    // Drain any available data before serving a heartbeat at the same cursor.
    wire [1:0] eligible = (|covers) ? covers : heartbeat;
    wire choice = !eligible[0];
    // Validated frame boundaries survive reordering, read locks and retirement.
    // UINT64_MAX is also a legal EOS; no valid boundary can exceed it.
    wire [63:0] earliest_end = terminal_limit[0] < terminal_limit[1] ? terminal_limit[0] : terminal_limit[1];
    wire inconsistent = observed_end[0] > earliest_end || observed_end[1] > earliest_end;
    wire terminal = decide && ((|end_marker) || inconsistent);
    wire copy_missing = (|ahead) || suspect || unknown_loss ||
                        damaged_end[0] > next_sequence || damaged_end[1] > next_sequence;
    wire deadline = wait_cycles == TIMER_BITS'(GAP_WAIT_CYCLES - 1);
    wire start = decide && |eligible && !terminal && !(unknown_loss && deadline);
    wire read_owner = ready ? choice : owner;
    wire configure = cfg_ready && cfg_valid;
    // Contradictory validated bounds invalidate a pending completion immediately.
    // Keep its bank locked until the downstream stream has finished draining.
    assign recovery_needed = !armed || inconsistent;
    assign fault_code = inconsistent ? FAULT_OVERLAP : latched_fault;
    assign fault_sequence = inconsistent ? earliest_end : latched_fault_sequence;
    // Host-facing freshness stays low across output stalls until the shared
    // retirement cursor reaches every validated range observed on either line.
    assign caught_up = armed && !(|end_seen) && !copy_missing &&
                       next_sequence >= observed_end[0] && next_sequence >= observed_end[1];
    assign idle = (&bank_idle) && ready;
    assign cfg_ready = rst_n && idle;
    // At EOS finish already-started frames so their integrity and bounds are
    // known before classifying the terminal checkpoint. No new frame can enter.
    assign ingress_enable = {2{!configure}} & ({2{!terminal}} | frame_active);
    assign s_axis_tready = available & ingress_enable;

    for (genvar i = 0; i < 2; i = i + 1) begin : port
        localparam integer PORT_INDEX = i;
        wire trusted = valid[PORT_INDEX] && !bad[PORT_INDEX];
        wire control_packet = count[PORT_INDEX] == 0 || count[PORT_INDEX] == 16'hffff;
        // The receive scanner has already checked that this sum cannot wrap.
        wire [63:0] range_end = seq[PORT_INDEX] + {48'd0, count[PORT_INDEX]};
        assign bad[PORT_INDEX] = valid[PORT_INDEX] && (error_code[PORT_INDEX] != 0 || pkt_session[PORT_INDEX] != session);
        assign old[PORT_INDEX] = trusted && (control_packet ? seq[PORT_INDEX] < next_sequence : range_end <= next_sequence);
        assign ahead[PORT_INDEX] = trusted && seq[PORT_INDEX] > next_sequence;
        assign covers[PORT_INDEX] = trusted && !control_packet && seq[PORT_INDEX] <= next_sequence && range_end > next_sequence;
        assign heartbeat[PORT_INDEX] = trusted && count[PORT_INDEX] == 0 && seq[PORT_INDEX] == next_sequence && !copy_missing;
        assign end_marker[PORT_INDEX] = trusted && count[PORT_INDEX] == 16'hffff && seq[PORT_INDEX] == next_sequence;
        // A heartbeat at the current cursor cannot vouch for a lost range.
        wire superseded = trusted && count[PORT_INDEX] == 0 && seq[PORT_INDEX] == next_sequence && copy_missing;
        wire discard_head = bad[PORT_INDEX] || old[PORT_INDEX] || superseded;
        wire pop = !armed || (retired && owner == PORT_INDEX) || (decide && discard_head);
        wire other_covers_cursor;
        assign buffered_repair[PORT_INDEX] = discard_head && other_covers_cursor;
        wire capture_done, capture_header_complete, capture_abort, capture_bad;
        wire [79:0] capture_session;
        wire [63:0] capture_sequence;
        wire [15:0] capture_count;
        wire control = capture_count == 0 || capture_count == 16'hffff;
        wire [64:0] range_limit = {1'b0, capture_sequence} + {49'd0, capture_count};
        wire [63:0] boundary = control ? capture_sequence : range_limit[63:0];
        wire same_session = capture_session == session;
        wire damaged = capture_bad || !same_session;
        wire usable_header = capture_header_complete && (!capture_abort || TRUST_ABORT_HEADER) &&
                             same_session && capture_sequence != 0;
        wire bounded = usable_header && !control && !range_limit[64];
        wire stale_control = usable_header && control && capture_sequence < next_sequence;
        // A datagram accepted on the last wait edge enters arbitration one cycle later.
        assign arriving_repair[PORT_INDEX] = capture_done && !damaged && !control &&
                    capture_sequence <= next_sequence && boundary > next_sequence;
        assign arriving_end[PORT_INDEX] = capture_done && !damaged && capture_count == 16'hffff &&
                    capture_sequence == next_sequence;
        assign unbounded_copy[PORT_INDEX] = capture_done && damaged && !bounded && !stale_control;
        // Record damage at TLAST even when the other slot is locked or an
        // earlier duplicate is at the head. A short repair covers only its prefix.
        always @(posedge clk or negedge rst_n) begin
            if (!rst_n) damaged_end[PORT_INDEX] <= 0;
            else if (configure) damaged_end[PORT_INDEX] <= cfg_next_sequence;
            else if (armed && capture_done && damaged && bounded && boundary > damaged_end[PORT_INDEX])
                damaged_end[PORT_INDEX] <= boundary;
        end
        always @(posedge clk or negedge rst_n) begin
            if (!rst_n) begin
                observed_end[PORT_INDEX] <= 0;
                terminal_limit[PORT_INDEX] <= 64'hffffffffffffffff;
                end_seen[PORT_INDEX] <= 0;
            end else if (configure) begin
                observed_end[PORT_INDEX] <= cfg_next_sequence;
                terminal_limit[PORT_INDEX] <= 64'hffffffffffffffff;
                end_seen[PORT_INDEX] <= 0;
            end else if (!recovery_needed && capture_done && (!damaged || bounded)) begin
                // A verified data header also constrains any later session end.
                if (capture_count == 16'hffff) end_seen[PORT_INDEX] <= 1;
                if (boundary > observed_end[PORT_INDEX]) observed_end[PORT_INDEX] <= boundary;
                if (capture_count == 16'hffff && capture_sequence < terminal_limit[PORT_INDEX])
                    terminal_limit[PORT_INDEX] <= capture_sequence;
            end
        end

        moldudp64_event_banks #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES), .REORDER(1), .EVENT_VERSION(EVENT_VERSION)) banks (
            .clk(clk), .rst_n(rst_n), .s_axis_tdata(s_axis_tdata[64*PORT_INDEX +: 64]),
            .s_axis_tkeep(s_axis_tkeep[8*PORT_INDEX +: 8]), .s_axis_tvalid(s_axis_tvalid[PORT_INDEX] && ingress_enable[PORT_INDEX]),
            .s_axis_tlast(s_axis_tlast[PORT_INDEX]), .s_axis_tuser(s_axis_tuser[PORT_INDEX]),
            .s_axis_tready(available[PORT_INDEX]), .idle(bank_idle[PORT_INDEX]), .packet_valid(valid[PORT_INDEX]),
            .frame_active(frame_active[PORT_INDEX]), .capture_done(capture_done), .capture_bad(capture_bad),
            .capture_header_complete(capture_header_complete), .capture_abort(capture_abort),
            .capture_session(capture_session), .capture_sequence(capture_sequence), .capture_count(capture_count),
            .packet_lock(start && choice == PORT_INDEX), .packet_pop(pop), .packet_session(pkt_session[PORT_INDEX]),
            .packet_sequence(seq[PORT_INDEX]), .packet_count(count[PORT_INDEX]), .packet_records(records[PORT_INDEX]),
            .packet_error(error_code[PORT_INDEX]), .record_read(record_read && read_owner == PORT_INDEX),
            .repair_cursor(next_sequence), .repair_session(session), .other_covers_cursor(other_covers_cursor),
            .record_index(record_index), .record_data(data[PORT_INDEX]), .record_offset(offset[PORT_INDEX])
        );
    end

    wire [63:0] prefix = next_sequence - seq[choice];
    moldudp64_record_retire #(.EVENT_VERSION(EVENT_VERSION), .PARALLEL_RECORD(PARALLEL_RECORD)) output_stage (
        .start_session(session), .start_sequence(seq[choice]), .start_count(count[choice]),
        .start_records(records[choice]), .start_skip(prefix[15:0]),
        .record_data(data[owner]), .record_offset(offset[owner]), .*
    );

    assign waiting_for_copy = decide && !terminal && (unknown_loss || (!start && copy_missing));
    wire repair_pending = !unknown_loss && !(|unbounded_copy) && (|arriving_repair || |buffered_repair);
    wire end_pending = |arriving_end || ((|end_seen) && earliest_end == next_sequence);

    // With no usable header a later data packet cannot establish the upper
    // bound of the lost range. Only a checkpoint or valid EOS can do that.
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) unknown_loss <= 0;
        else if (configure) unknown_loss <= 0;
        else if (armed && |unbounded_copy) unknown_loss <= 1;
    end
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            armed <= 0;
            owner <= 0;
            suspect <= 0;
            wait_cycles <= 0;
            session <= 0;
            next_sequence <= 0;
            latched_fault <= FAULT_UNCONFIGURED;
            latched_fault_sequence <= 0;
        end else if (configure) begin
            armed <= cfg_next_sequence != 0;
            if (cfg_next_sequence != 0) begin
                session <= cfg_session;
                next_sequence <= cfg_next_sequence;
            end
            latched_fault <= cfg_next_sequence == 0 ? FAULT_MALFORMED : 0;
            latched_fault_sequence <= 0;
            suspect <= 0;
            wait_cycles <= 0;
        end else if (terminal && (inconsistent || frame_active == 0)) begin
            armed <= 0;
            latched_fault <= inconsistent ? FAULT_OVERLAP : FAULT_SESSION_END;
            latched_fault_sequence <= earliest_end;
        end else if (waiting_for_copy && deadline && !repair_pending && !end_pending) begin
            armed <= 0;
            latched_fault <= FAULT_GAP;
            latched_fault_sequence <= next_sequence;
        end else if (start) begin
            owner <= choice;
            wait_cycles <= unknown_loss ? wait_cycles + 1'b1 : 0;
            suspect <= 0;
        end else if (retired && !inconsistent) begin
            next_sequence <= m_completion_next_sequence;
        end else if (waiting_for_copy) begin
            suspect <= 1;
            if (!deadline) wait_cycles <= wait_cycles + 1'b1;
        end
    end
endmodule
