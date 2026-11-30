`timescale 1ns/1ps

// One input frame per UDP payload. A bank becomes visible only after TLAST.
module nexus_streaming_mold_ingress #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter integer EVENT_VERSION = 1,
    localparam integer RECORD_BITS = EVENT_VERSION == 2 ? 320 : 256
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [63:0] s_axis_tdata,
    input  wire [7:0]  s_axis_tkeep,
    input  wire        s_axis_tvalid,
    input  wire        s_axis_tlast,
    input  wire        s_axis_tuser,
    output wire        s_axis_tready,

    input  wire        cfg_valid,
    output wire        cfg_ready,
    input  wire [79:0] cfg_session,
    input  wire [63:0] cfg_next_sequence,

    output wire [63:0] m_axis_tdata,
    output wire [7:0]  m_axis_tkeep,
    output wire        m_axis_tvalid,
    output wire        m_axis_tlast,
    input  wire        m_axis_tready,
    output wire [79:0] m_order_session,
    output wire [63:0] m_order_sequence,
    output wire        m_order_packet_last,

    output wire        m_completion_valid,
    input  wire        m_completion_ready,
    output wire [79:0] m_completion_session,
    output wire [63:0] m_completion_first_sequence,
    output wire [63:0] m_completion_next_sequence,
    output wire [15:0] m_completion_message_count,
    output wire [31:0] m_completion_record_count,

    output wire        recovery_needed,
    output wire [3:0]  fault_code,
    output wire [63:0] fault_sequence,
    output wire [63:0] expected_sequence,
    output wire        duplicate_pulse,
    output wire        accepted_pulse,
    output wire        decoder_reject,
    output wire        idle,
    output wire        caught_up
);
    wire bank_ready, bank_idle, retire_ready, retired;
    wire packet_valid, packet_accept, packet_ready;
    wire [79:0] packet_session;
    wire [63:0] packet_sequence;
    wire [15:0] packet_count, packet_records;
    wire [3:0] packet_error;
    wire record_read;
    wire [15:0] record_index, record_offset;
    wire [RECORD_BITS-1:0] record_data;
    wire configure = cfg_valid && cfg_ready;
    wire decide = packet_valid && retire_ready;
    wire drop = decide && packet_ready && !packet_accept;

    assign s_axis_tready = bank_ready && !configure;
    assign idle = bank_idle && retire_ready;
    // Each complete frame remains in its bank until classified or retired.
    // A partial frame alone cannot establish a new sequence boundary.
    assign caught_up = !recovery_needed && !packet_valid;
    // Format faults are resolved by the receive scanner before admission.
    assign decoder_reject = 1'b0;

    moldudp64_event_banks #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES), .EVENT_VERSION(EVENT_VERSION)) banks (
        .clk(clk), .rst_n(rst_n),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid && !configure), .s_axis_tlast(s_axis_tlast),
        .s_axis_tuser(s_axis_tuser), .s_axis_tready(bank_ready), .idle(bank_idle),
        .packet_valid(packet_valid), .packet_lock(1'b0), .packet_pop(drop || retired),
        .packet_session(packet_session), .packet_sequence(packet_sequence), .packet_count(packet_count),
        .packet_error(packet_error), .packet_records(packet_records),
        .repair_cursor(64'd0), .repair_session(80'd0), .other_covers_cursor(),
        .record_read(record_read), .record_index(record_index), .record_data(record_data),
        .record_offset(record_offset)
    );

    mold_session_gate gate (
        .clk(clk), .rst_n(rst_n), .quiescent(idle), .cfg_valid(cfg_valid), .cfg_ready(cfg_ready),
        .cfg_session(cfg_session), .cfg_next_sequence(cfg_next_sequence),
        .packet_valid(decide), .packet_ready(packet_ready), .packet_accept(packet_accept),
        .packet_session(packet_session), .packet_sequence(packet_sequence),
        .packet_count(packet_count), .packet_error(packet_error),
        .recovery_needed(recovery_needed), .fault_code(fault_code), .fault_sequence(fault_sequence),
        .expected_sequence(expected_sequence), .duplicate_pulse(duplicate_pulse),
        .accepted_pulse(accepted_pulse)
    );

    moldudp64_record_retire #(.EVENT_VERSION(EVENT_VERSION)) output_stage (
        .start(packet_accept), .start_session(packet_session), .start_sequence(packet_sequence),
        .start_count(packet_count), .start_records(packet_records), .start_skip(16'd0),
        .ready(retire_ready), .*
    );
endmodule

// A reader can lock a completed slot until its descriptor retires. The optional
// reorder policy exposes an earlier complete packet while waiting for a gap.
module moldudp64_event_banks #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter bit REORDER = 0,
    parameter integer EVENT_VERSION = 1,
    localparam integer RECORD_BITS = EVENT_VERSION == 2 ? 320 : 256
) (
    input wire clk, rst_n,
    input wire [63:0] s_axis_tdata,
    input wire [7:0] s_axis_tkeep,
    input wire s_axis_tvalid, s_axis_tlast, s_axis_tuser,
    output wire s_axis_tready, idle,
    output wire packet_valid,
    output wire frame_active, capture_done, capture_header_complete, capture_abort, capture_bad,
    output wire [79:0] capture_session,
    output wire [63:0] capture_sequence,
    output wire [15:0] capture_count,
    input wire packet_lock, packet_pop,
    output wire [79:0] packet_session,
    output wire [63:0] packet_sequence,
    output wire [15:0] packet_count,
    output wire [3:0] packet_error,
    output wire [15:0] packet_records,
    input wire record_read,
    input wire [15:0] record_index,
    output wire [RECORD_BITS-1:0] record_data,
    output wire [15:0] record_offset,
    input wire [63:0] repair_cursor,
    input wire [79:0] repair_session,
    output wire other_covers_cursor
);
    localparam integer MAX_RECORDS = (MAX_PACKET_BYTES - 20) / (EVENT_VERSION == 2 ? 21 : 38);
    localparam integer ADDR_BITS = MAX_RECORDS <= 1 ? 1 : $clog2(MAX_RECORDS);

    generate
        if (MAX_PACKET_BYTES < 24 || MAX_PACKET_BYTES > 65528 || MAX_PACKET_BYTES % 8 != 0) begin : invalid_capacity
            initial $fatal(1, "MAX_PACKET_BYTES must be a multiple of 8 in [24,65528]");
        end
    endgenerate

    reg [1:0] occupied;
    reg receiving, active_write, oldest, locked, locked_slot, abort_seen;
    reg [63:0] sequences [0:1];
    wire full = &occupied;
    wire write_slot = receiving ? active_write : occupied[0];
    wire prefer_second = REORDER && sequences[1] != sequences[0] ?
                         sequences[1] < sequences[0] : oldest;
    wire read_slot = locked ? locked_slot : (full ? prefer_second : occupied[1]);
    wire transfer = s_axis_tvalid && s_axis_tready;
    assign s_axis_tready = rst_n && !full;
    assign packet_valid = rst_n && |occupied;
    assign idle = rst_n && !receiving && occupied == 0;

    wire [79:0] frame_session;
    wire [63:0] frame_sequence;
    wire [15:0] frame_count;
    wire [3:0] frame_error;
    wire frame_header_complete;
    wire event_valid;
    wire [RECORD_BITS-1:0] event_data;
    wire [15:0] event_offset;

    moldudp64_rx_scan #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES), .EVENT_VERSION(EVENT_VERSION)) scanner (
        .clk(clk), .rst_n(rst_n), .advance(transfer),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .frame_session(frame_session), .frame_sequence(frame_sequence),
        .frame_count(frame_count), .frame_error(frame_error), .frame_bytes(),
        .frame_header_complete(frame_header_complete),
        .event_valid(event_valid), .event_data(event_data), .event_offset(event_offset)
    );

    assign frame_active = receiving;
    assign capture_done = transfer && s_axis_tlast;
    assign capture_header_complete = frame_header_complete;
    assign capture_abort = abort_seen || s_axis_tuser;
    assign capture_bad = frame_error != 0;
    assign capture_session = frame_session;
    assign capture_sequence = frame_sequence;
    assign capture_count = frame_count;

    reg [15:0] record_count;
    wire [15:0] next_record_count = record_count + {15'd0, event_valid};
    reg [115:0] header [0:1];
    assign {packet_session, packet_count, packet_error, packet_records} = header[read_slot];
    assign packet_sequence = sequences[read_slot];
    if (REORDER) begin : repair_probe
        // A retired duplicate can hide an already accepted repair for one arbitration edge.
        wire other = !read_slot;
        wire [79:0] other_session;
        wire [15:0] other_count, other_records;
        wire [3:0] other_error;
        assign {other_session, other_count, other_error, other_records} = header[other];
        wire [63:0] first = sequences[other];
        wire [63:0] limit = first + {48'd0, other_count};
        assign other_covers_cursor = full && other_error == 0 && other_session == repair_session &&
                other_count != 16'hffff && first <= repair_cursor && repair_cursor < limit;
    end else begin : fifo_only
        assign other_covers_cursor = 0;
    end

    // The memory has one write and one read port. Only the owning packet's
    // descriptor exposes its records, so reset can invalidate both slots in O(1).
    reg [RECORD_BITS+15:0] events [0:(2 << ADDR_BITS)-1];
    reg [RECORD_BITS+15:0] read_event;
    assign {record_offset, record_data} = read_event;
    always @(posedge clk) begin
        if (transfer && event_valid)
            events[{write_slot, record_count[ADDR_BITS-1:0]}] <= {event_offset, event_data};
        if (transfer && s_axis_tlast) begin
            header[write_slot] <= {frame_session, frame_count, frame_error, next_record_count};
            sequences[write_slot] <= frame_sequence;
        end
        if (record_read && packet_valid)
            read_event <= events[{read_slot, record_index[ADDR_BITS-1:0]}];
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            occupied <= 0;
            active_write <= 0;
            oldest <= 0;
            locked <= 0;
            locked_slot <= 0;
            receiving <= 0;
            abort_seen <= 0;
            record_count <= 0;
        end else begin
            if (packet_valid && packet_lock) begin
                locked <= 1;
                locked_slot <= read_slot;
            end
            if (packet_valid && packet_pop) begin
                occupied[read_slot] <= 0;
                oldest <= !read_slot;
                locked <= 0;
            end
            if (transfer) begin
                active_write <= write_slot;
                receiving <= !s_axis_tlast;
                // Preserve transport integrity independently of the first parser error.
                abort_seen <= !s_axis_tlast && (abort_seen || s_axis_tuser);
                if (s_axis_tlast) begin
                    occupied[write_slot] <= 1;
                    if (!packet_valid) oldest <= write_slot;
                    record_count <= 0;
                end else begin
                    record_count <= next_record_count;
                end
            end
        end
    end
endmodule

// Issue a read on admission and prefetch the next record on the final beat.
// A skip is a count of source messages, including empty and non-Add blocks.
module moldudp64_record_retire #(
    parameter integer EVENT_VERSION = 1,
    parameter bit PARALLEL_RECORD = 0,
    localparam integer RECORD_BITS = EVENT_VERSION == 2 ? 320 : 256,
    localparam integer OUTPUT_BITS = PARALLEL_RECORD ? RECORD_BITS : 64
) (
    input wire clk, rst_n, start,
    input wire [79:0] start_session,
    input wire [63:0] start_sequence,
    input wire [15:0] start_count, start_records, start_skip,
    output wire ready, retired,
    output wire record_read,
    output wire [15:0] record_index,
    input wire [RECORD_BITS-1:0] record_data,
    input wire [15:0] record_offset,
    output wire [OUTPUT_BITS-1:0] m_axis_tdata,
    output wire [OUTPUT_BITS/8-1:0] m_axis_tkeep,
    output wire m_axis_tvalid, m_axis_tlast,
    input wire m_axis_tready,
    output wire [79:0] m_order_session,
    output wire [63:0] m_order_sequence,
    output wire m_order_packet_last,
    output wire m_completion_valid,
    input wire m_completion_ready,
    output reg [79:0] m_completion_session,
    output reg [63:0] m_completion_first_sequence, m_completion_next_sequence,
    output reg [15:0] m_completion_message_count,
    output reg [31:0] m_completion_record_count
);
    localparam [1:0] IDLE = 0, DATA = 1, COMPLETE = 2;
    reg [1:0] state;
    reg [$clog2(RECORD_BITS/64)-1:0] beat;
    reg [15:0] index_q, record_limit, message_count, skip;
    reg [63:0] first;
    wire skip_record = record_offset < skip;
    wire emit_beat = m_axis_tvalid && m_axis_tready;
    wire next_record = state == DATA && (skip_record || (emit_beat && m_axis_tlast));
    wire more_records = index_q + 16'd1 < record_limit;

    assign ready = rst_n && state == IDLE;
    assign retired = m_completion_valid && m_completion_ready;
    assign record_read = (ready && start && start_records != 0) || (next_record && more_records);
    assign record_index = ready ? 16'd0 : index_q + 16'd1;
    // V2 stores the message position relative to the committed suffix.
    wire [15:0] committed_offset = record_offset - skip;
    if (PARALLEL_RECORD) begin : native_record
        // An on-chip consumer takes the bank word in one transfer.
        if (EVENT_VERSION == 2)
            assign m_axis_tdata = {16'd0, committed_offset, record_data[287:0]};
        else
            assign m_axis_tdata = record_data;
    end else begin : serial_record
        wire [63:0] record_word = record_data[beat*64 +: 64];
        assign m_axis_tdata = EVENT_VERSION == 2 && beat == 4 ?
                              {16'd0, committed_offset, record_word[31:0]} : record_word;
    end
    assign m_axis_tkeep = {OUTPUT_BITS/8{1'b1}};
    assign m_axis_tvalid = rst_n && state == DATA && !skip_record;
    assign m_axis_tlast = PARALLEL_RECORD || beat == RECORD_BITS/64 - 1;
    assign m_order_session = m_completion_session;
    assign m_order_sequence = first + {48'd0, record_offset};
    assign m_order_packet_last = record_offset + 16'd1 == message_count;
    assign m_completion_valid = rst_n && state == COMPLETE;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= IDLE;
            beat <= 0;
            index_q <= 0;
            first <= 0;
            message_count <= 0;
            skip <= 0;
            record_limit <= 0;
            m_completion_session <= 0;
            m_completion_first_sequence <= 0;
            m_completion_next_sequence <= 0;
            m_completion_message_count <= 0;
            m_completion_record_count <= 0;
        end else begin
            case (state)
                IDLE: if (start) begin
                    state <= start_records == 0 ? COMPLETE : DATA;
                    beat <= 0;
                    index_q <= 0;
                    first <= start_sequence;
                    message_count <= start_count;
                    record_limit <= start_records;
                    skip <= start_skip;
                    m_completion_session <= start_session;
                    m_completion_first_sequence <= start_sequence + {48'd0, start_skip};
                    m_completion_next_sequence <= start_sequence + {48'd0, start_count};
                    m_completion_message_count <= start_count - start_skip;
                    m_completion_record_count <= 0;
                end
                DATA: begin
                    if (emit_beat) begin
                        beat <= m_axis_tlast ? 0 : beat + 1'b1;
                        if (m_axis_tlast)
                            m_completion_record_count <= m_completion_record_count + 32'd1;
                    end
                    if (next_record) begin
                        if (more_records) index_q <= index_q + 16'd1;
                        else state <= COMPLETE;
                    end
                end
                COMPLETE: if (retired) state <= IDLE;
                default: state <= IDLE;
            endcase
        end
    end
endmodule
