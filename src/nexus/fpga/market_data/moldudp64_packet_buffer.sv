`timescale 1ns/1ps

module moldudp64_packet_buffer #(
    parameter integer MAX_PACKET_BYTES = 2048
) (
    input  wire         clk,
    input  wire         rst_n,
    input  wire [63:0]  s_axis_tdata,
    input  wire [7:0]   s_axis_tkeep,
    input  wire         s_axis_tvalid,
    input  wire         s_axis_tlast,
    input  wire         s_axis_tuser,
    output wire         s_axis_tready,

    output wire         packet_valid,
    input  wire         packet_ready,
    input  wire         packet_accept,
    output wire [79:0]  packet_session,
    output wire [63:0]  packet_sequence,
    output wire [15:0]  packet_count,
    output wire [15:0]  packet_bytes,
    output wire [3:0]   packet_error,

    output reg  [63:0]  m_axis_tdata,
    output reg  [7:0]   m_axis_tkeep,
    output wire         m_axis_tvalid,
    output reg          m_axis_tlast,
    input  wire         m_axis_tready,
    output wire [79:0]  m_msg_session,
    output reg  [63:0]  m_msg_sequence,
    output reg  [15:0]  m_msg_length,
    output wire         m_msg_packet_last,
    output wire         idle
);

    // One already validated UDP payload per input frame, lane zero first.
    // Receive and validate before publishing anything; only one packet is buffered.
    localparam integer WORDS = MAX_PACKET_BYTES / 8;
    localparam integer ADDR_W = (WORDS > 1) ? $clog2(WORDS) : 1;
    localparam [3:0] ERR_NONE = 0;
    localparam [2:0] RECEIVE = 3'd0, DECIDE = 3'd1, FETCH = 3'd2,
                     UNPACK = 3'd3, SEND = 3'd4;
    localparam [2:0] LENGTH_HI = 3'd1, LENGTH_LO = 3'd2, BODY = 3'd3;

    generate
        if (MAX_PACKET_BYTES < 24 || MAX_PACKET_BYTES > 65528 ||
            MAX_PACKET_BYTES % 8 != 0) begin : invalid_capacity
            initial $fatal(1, "MAX_PACKET_BYTES must be a multiple of 8 in [24,65528]");
        end
    endgenerate

    // One synchronous read port and one write port; RAM contents do not need reset.
    reg [63:0] memory [0:WORDS-1];
    reg [63:0] read_word;
    reg [ADDR_W:0] write_word;
    reg [16:0] received_bytes;
    reg receiving_packet;
    reg [2:0] state;

    reg [79:0] session_q;
    reg [63:0] sequence_q;
    reg [15:0] count_q;
    reg [3:0] error_q;
    wire [79:0] frame_session;
    wire [63:0] frame_sequence;
    wire [15:0] frame_count;
    wire [16:0] frame_bytes;
    wire [3:0] frame_error;

    reg [15:0] read_pos;
    reg [2:0] replay_phase;
    reg [7:0] length_hi;
    reg [15:0] replay_remaining;
    reg [15:0] replay_blocks;
    reg [2:0] output_lane;
    wire [7:0] replay_byte = read_word[read_pos[2:0] * 8 +: 8];

    assign s_axis_tready = rst_n && state == RECEIVE;
    assign packet_valid = rst_n && state == DECIDE;
    assign packet_session = session_q;
    assign packet_sequence = sequence_q;
    assign packet_count = count_q;
    assign packet_bytes = received_bytes[15:0];
    assign packet_error = error_q;
    assign m_axis_tvalid = rst_n && state == SEND;
    assign m_msg_session = session_q;
    assign m_msg_packet_last = replay_blocks == 16'd1;
    assign idle = rst_n && state == RECEIVE && !receiving_packet;

    moldudp64_rx_scan #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES)) scanner (
        .clk(clk), .rst_n(rst_n), .advance(s_axis_tvalid && s_axis_tready),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .frame_session(frame_session), .frame_sequence(frame_sequence), .frame_count(frame_count),
        .frame_bytes(frame_bytes), .frame_error(frame_error),
        .event_valid(), .event_data(), .event_offset()
    );

    always @(posedge clk) begin
        if (rst_n && state == RECEIVE && s_axis_tvalid && write_word < WORDS)
            memory[write_word[ADDR_W-1:0]] <= s_axis_tdata;
        if (rst_n && state == FETCH)
            read_word <= memory[read_pos >> 3];
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= RECEIVE;
            receiving_packet <= 1'b0;
            write_word <= 0;
            received_bytes <= 0;
            session_q <= 0;
            sequence_q <= 0;
            count_q <= 0;
            error_q <= ERR_NONE;
            read_pos <= 0;
            replay_phase <= LENGTH_HI;
            length_hi <= 0;
            replay_remaining <= 0;
            replay_blocks <= 0;
            output_lane <= 0;
            m_axis_tdata <= 0;
            m_axis_tkeep <= 0;
            m_axis_tlast <= 0;
            m_msg_sequence <= 0;
            m_msg_length <= 0;
        end else begin
            case (state)
                RECEIVE: if (s_axis_tvalid) begin
                    receiving_packet <= 1'b1;
                    if (write_word < WORDS) write_word <= write_word + 1'b1;
                    received_bytes <= frame_bytes;
                    session_q <= frame_session;
                    sequence_q <= frame_sequence;
                    count_q <= frame_count;
                    error_q <= frame_error;
                    if (s_axis_tlast) state <= DECIDE;
                end
                DECIDE: if (packet_ready) begin
                    if (packet_accept && error_q == ERR_NONE && count_q != 0 && count_q != 16'hffff) begin
                        read_pos <= 16'd20;
                        replay_phase <= LENGTH_HI;
                        replay_blocks <= count_q;
                        m_msg_sequence <= sequence_q;
                        m_axis_tdata <= 0;
                        m_axis_tkeep <= 0;
                        m_axis_tlast <= 0;
                        output_lane <= 0;
                        state <= FETCH;
                    end else begin
                        state <= RECEIVE;
                        receiving_packet <= 1'b0;
                        write_word <= 0;
                        received_bytes <= 0;
                        session_q <= 0;
                        sequence_q <= 0;
                        count_q <= 0;
                        error_q <= ERR_NONE;
                    end
                end
                FETCH: state <= UNPACK;
                UNPACK: begin
                    read_pos <= read_pos + 16'd1;
                    state <= read_pos[2:0] == 3'd7 ? FETCH : UNPACK;
                    case (replay_phase)
                        LENGTH_HI: begin
                            length_hi <= replay_byte;
                            replay_phase <= LENGTH_LO;
                        end
                        LENGTH_LO: begin
                            m_msg_length <= {length_hi, replay_byte};
                            replay_remaining <= {length_hi, replay_byte};
                            replay_phase <= BODY;
                            if ({length_hi, replay_byte} == 16'd0) begin
                                m_axis_tlast <= 1'b1;
                                state <= SEND;
                            end
                        end
                        default: begin
                            m_axis_tdata[output_lane * 8 +: 8] <= replay_byte;
                            m_axis_tkeep[output_lane] <= 1'b1;
                            replay_remaining <= replay_remaining - 16'd1;
                            output_lane <= output_lane + 3'd1;
                            if (output_lane == 3'd7 || replay_remaining == 16'd1) begin
                                m_axis_tlast <= replay_remaining == 16'd1;
                                state <= SEND;
                            end
                        end
                    endcase
                end
                SEND: if (m_axis_tready) begin
                    m_axis_tdata <= 0;
                    m_axis_tkeep <= 0;
                    output_lane <= 0;
                    state <= FETCH;
                    if (m_axis_tlast) begin
                        m_axis_tlast <= 0;
                        if (replay_blocks == 16'd1) begin
                            state <= RECEIVE;
                            receiving_packet <= 1'b0;
                            write_word <= 0;
                            received_bytes <= 0;
                            session_q <= 0;
                            sequence_q <= 0;
                            count_q <= 0;
                            error_q <= ERR_NONE;
                        end else begin
                            replay_blocks <= replay_blocks - 16'd1;
                            m_msg_sequence <= m_msg_sequence + 64'd1;
                            replay_phase <= LENGTH_HI;
                        end
                    end
                end
                default: state <= RECEIVE;
            endcase
        end
    end
endmodule

// Beat scanner shared by the buffered and streaming ingress paths. The outputs
// describe the current beat; a consumer samples them only on an input transfer.
// Only frame metadata is final at TLAST. Earlier records remain speculative.
module moldudp64_rx_scan #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter integer EVENT_VERSION = 1,
    localparam integer RECORD_BITS = EVENT_VERSION == 2 ? 320 : 256
) (
    input wire clk, rst_n, advance,
    input wire [63:0] s_axis_tdata,
    input wire [7:0] s_axis_tkeep,
    input wire s_axis_tlast, s_axis_tuser,
    output wire [79:0] frame_session,
    output wire [63:0] frame_sequence,
    output wire [15:0] frame_count,
    output wire [16:0] frame_bytes,
    output wire [3:0] frame_error,
    output wire frame_header_complete,
    output reg event_valid,
    output reg [RECORD_BITS-1:0] event_data,
    output reg [15:0] event_offset
);
    localparam [3:0] ERR_NONE = 4'd0, ERR_KEEP = 4'd1, ERR_CAPACITY = 4'd2,
                     ERR_HEADER = 4'd3, ERR_LENGTH = 4'd4, ERR_BODY = 4'd5,
                     ERR_COUNT = 4'd6, ERR_SEQUENCE = 4'd7, ERR_ITCH = 4'd8,
                     ERR_UPSTREAM = 4'd9;
    localparam [2:0] HEADER = 3'd0, LENGTH_HI = 3'd1, LENGTH_LO = 3'd2,
                     BODY = 3'd3, DONE = 3'd4;

    if (EVENT_VERSION != 1 && EVENT_VERSION != 2)
        initial $fatal(1, "Supported event formats are 1 and 2");

    function automatic is_lifecycle(input [7:0] kind);
        case (kind)
            "A": is_lifecycle = 1'b1;
            "F", "E", "C", "X", "D", "U": is_lifecycle = EVENT_VERSION == 2;
            default: is_lifecycle = 1'b0;
        endcase
    endfunction

    // TotalView-ITCH 5.0 wire lengths. Extensions must carry the common header.
    function automatic valid_itch_length(input [7:0] msg_type, input [15:0] length);
        case (msg_type)
            "S", "W":      valid_itch_length = length == 16'd12;
            "B", "D":      valid_itch_length = length == 16'd19;
            "Y", "N":      valid_itch_length = length == 16'd20;
            "h":           valid_itch_length = length == 16'd21;
            "X":           valid_itch_length = length == 16'd23;
            "H":           valid_itch_length = length == 16'd25;
            "L":           valid_itch_length = length == 16'd26;
            "K":           valid_itch_length = length == 16'd28;
            "E":           valid_itch_length = length == 16'd31;
            "J", "U", "V": valid_itch_length = length == 16'd35;
            "A", "C":      valid_itch_length = length == 16'd36;
            "R":           valid_itch_length = length == 16'd39;
            "F", "Q":      valid_itch_length = length == 16'd40;
            "P":           valid_itch_length = length == 16'd44;
            "O":           valid_itch_length = length == 16'd48;
            "I":           valid_itch_length = length == 16'd50;
            default:       valid_itch_length = length >= 16'd11;
        endcase
    endfunction

    // One register spans eight byte transitions. Keep its binary encoding to
    // avoid enumerating the input combinations of an entire beat as FSM arcs.
    (* fsm_encoding = "none" *) reg [2:0] phase_q;
    reg [2:0] phase_d;
    reg [4:0] header_pos_q, header_pos_d;
    reg [79:0] session_q, session_d;
    reg [63:0] sequence_q, sequence_d;
    reg [15:0] count_q, count_d;
    reg [15:0] blocks_q, blocks_d;
    reg [15:0] length_q, length_d;
    reg [15:0] remaining_q, remaining_d;
    reg [15:0] body_pos_q, body_pos_d;
    reg [7:0] type_q, type_d;
    reg [31:0] quantity_q, quantity_d;
    reg [3:0] error_q, error_d;
    reg [3:0] lane_count;
    reg [64:0] sequence_end;
    reg [7:0] byte_value;
    integer lane;


    reg [16:0] received_bytes, next_byte_count;
    reg [15:0] locate_q, locate_d;
    reg [47:0] timestamp_q, timestamp_d;
    reg [63:0] order_id_q, order_id_d;
    reg [31:0] price_q, price_d;
    reg buy_q, buy_d;
    reg [63:0] extra_q, extra_d;

    assign frame_session = session_d;
    assign frame_sequence = sequence_d;
    assign frame_count = count_d;
    assign frame_bytes = next_byte_count > MAX_PACKET_BYTES ? MAX_PACKET_BYTES + 1 : next_byte_count;
    assign frame_error = error_d;
    assign frame_header_complete = phase_d != HEADER;

    // The byte-state transition is unrolled across the eight lanes of a beat.
    // An error is sticky through TLAST; a rejected frame is drained without output.
    always @* begin
        phase_d = phase_q;
        header_pos_d = header_pos_q;
        session_d = session_q;
        sequence_d = sequence_q;
        count_d = count_q;
        blocks_d = blocks_q;
        length_d = length_q;
        remaining_d = remaining_q;
        body_pos_d = body_pos_q;
        type_d = type_q;
        quantity_d = quantity_q;
        error_d = error_q;
        locate_d = locate_q;
        timestamp_d = timestamp_q;
        order_id_d = order_id_q;
        price_d = price_q;
        buy_d = buy_q;
        extra_d = extra_q;
        event_valid = 1'b0;
        event_data = 0;
        event_offset = 0;
        lane_count = 4'd0;
        sequence_end = 65'd0;
        byte_value = 8'd0;

        for (lane = 0; lane < 8; lane = lane + 1)
            lane_count = lane_count + {3'd0, s_axis_tkeep[lane]};
        next_byte_count = received_bytes + {13'd0, lane_count};

        // A transport or CDC abort marker quarantines the complete packet.
        if (error_d == ERR_NONE && s_axis_tuser)
            error_d = ERR_UPSTREAM;
        if (error_d == ERR_NONE &&
            ((!s_axis_tlast && s_axis_tkeep != 8'hff) ||
             (s_axis_tlast && (s_axis_tkeep == 8'd0 ||
                              (s_axis_tkeep & (s_axis_tkeep + 8'd1)) != 8'd0))))
            error_d = ERR_KEEP;
        if (error_d == ERR_NONE && next_byte_count > MAX_PACKET_BYTES)
            error_d = ERR_CAPACITY;

        for (lane = 0; lane < 8; lane = lane + 1) begin
            byte_value = s_axis_tdata[lane * 8 +: 8];
            if (s_axis_tkeep[lane] && error_d == ERR_NONE) begin
                case (phase_d)
                    HEADER: begin
                        if (header_pos_d < 5'd10)
                            session_d = {session_d[71:0], byte_value};
                        else if (header_pos_d < 5'd18)
                            sequence_d = {sequence_d[55:0], byte_value};
                        else
                            count_d = {count_d[7:0], byte_value};
                        if (header_pos_d == 5'd19) begin
                            if (sequence_d == 64'd0) begin
                                error_d = ERR_SEQUENCE;
                            end else if (count_d == 16'd0 || count_d == 16'hffff) begin
                                phase_d = DONE;
                            end else begin
                                sequence_end = {1'b0, sequence_d} + {49'd0, count_d};
                                if (sequence_end[64]) error_d = ERR_SEQUENCE;
                                blocks_d = count_d;
                                phase_d = LENGTH_HI;
                            end
                        end else begin
                            header_pos_d = header_pos_d + 5'd1;
                        end
                    end
                    LENGTH_HI: begin
                        length_d = {byte_value, 8'd0};
                        phase_d = LENGTH_LO;
                    end
                    LENGTH_LO: begin
                        length_d = {length_d[15:8], byte_value};
                        remaining_d = length_d;
                        body_pos_d = 16'd0;
                        type_d = 8'd0;
                        quantity_d = 32'd0;
                        price_d = 0;
                        buy_d = 0;
                        extra_d = 0;
                        if (length_d == 16'd0) begin
                            blocks_d = blocks_d - 16'd1;
                            phase_d = blocks_d == 16'd0 ? DONE : LENGTH_HI;
                        end else begin
                            phase_d = BODY;
                        end
                    end
                    BODY: begin
                        if (body_pos_d == 16'd0) begin
                            type_d = byte_value;
                            if (!valid_itch_length(byte_value, length_d))
                                error_d = ERR_ITCH;
                        end
                        if (is_lifecycle(type_d)) begin
                            if (body_pos_d == 1 || body_pos_d == 2)
                                locate_d = {locate_d[7:0], byte_value};
                            if (body_pos_d >= 5 && body_pos_d <= 10)
                                timestamp_d = {timestamp_d[39:0], byte_value};
                            if (body_pos_d >= 11 && body_pos_d <= 18)
                                order_id_d = {order_id_d[55:0], byte_value};
                            case (type_d)
                                "A", "F": begin
                                    if (body_pos_d == 19) begin
                                        buy_d = byte_value == "B";
                                        if (!buy_d && byte_value != "S") error_d = ERR_ITCH;
                                    end
                                    if (body_pos_d >= 20 && body_pos_d <= 23) begin
                                        quantity_d = {quantity_d[23:0], byte_value};
                                        if (body_pos_d == 23 && quantity_d == 0) error_d = ERR_ITCH;
                                    end
                                    if (body_pos_d >= 32 && body_pos_d <= 35)
                                        price_d = {price_d[23:0], byte_value};
                                    if (type_d == "F" && body_pos_d >= 36)
                                        extra_d = {32'd0, extra_d[23:0], byte_value};
                                end
                                "E", "C", "X": begin
                                    if (body_pos_d >= 19 && body_pos_d <= 22)
                                        quantity_d = {quantity_d[23:0], byte_value};
                                    if (type_d == "C" && body_pos_d == 31 &&
                                        byte_value != "Y" && byte_value != "N")
                                        error_d = ERR_ITCH;
                                    if (type_d == "C" && body_pos_d >= 32)
                                        price_d = {price_d[23:0], byte_value};
                                end
                                "U": begin
                                    if (body_pos_d >= 19 && body_pos_d <= 26)
                                        extra_d = {extra_d[55:0], byte_value};
                                    if (body_pos_d >= 27 && body_pos_d <= 30)
                                        quantity_d = {quantity_d[23:0], byte_value};
                                    if (body_pos_d >= 31)
                                        price_d = {price_d[23:0], byte_value};
                                end
                                default: begin end
                            endcase
                            // The shortest supported frame is a 19-byte Delete and a two-byte
                            // length prefix. At most one event can finish in an input beat.
                            if (remaining_d == 1) begin
                                if (type_d != "D" && quantity_d == 0) error_d = ERR_ITCH;
                                event_valid = error_d == ERR_NONE;
                                event_offset = count_d - blocks_d;
                                if (EVENT_VERSION == 2)
                                    event_data = {47'd0, buy_d, locate_d, extra_d, quantity_d,
                                                  price_d, 8'd2, type_d, timestamp_d, order_id_d};
                                else
                                    event_data = {47'd0, buy_d, locate_d, quantity_d, price_d,
                                                  16'd0, timestamp_d, order_id_d};
                            end
                        end
                        remaining_d = remaining_d - 16'd1;
                        body_pos_d = body_pos_d + 16'd1;
                        if (remaining_d == 16'd0) begin
                            blocks_d = blocks_d - 16'd1;
                            phase_d = blocks_d == 16'd0 ? DONE : LENGTH_HI;
                        end
                    end
                    default: error_d = ERR_COUNT;
                endcase
            end
        end

        if (s_axis_tlast && error_d == ERR_NONE) begin
            case (phase_d)
                HEADER: error_d = ERR_HEADER;
                LENGTH_HI: error_d = ERR_COUNT;
                LENGTH_LO: error_d = ERR_LENGTH;
                BODY: error_d = ERR_BODY;
                default: begin end
            endcase
        end
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            received_bytes <= 0;
            phase_q <= HEADER;
            header_pos_q <= 0;
            session_q <= 0;
            sequence_q <= 0;
            count_q <= 0;
            blocks_q <= 0;
            length_q <= 0;
            remaining_q <= 0;
            body_pos_q <= 0;
            type_q <= 0;
            quantity_q <= 0;
            error_q <= ERR_NONE;
            locate_q <= 0;
            timestamp_q <= 0;
            order_id_q <= 0;
            price_q <= 0;
            buy_q <= 0;
            extra_q <= 0;
        end else if (advance) begin
            received_bytes <= s_axis_tlast ? 0 : frame_bytes;
            phase_q <= s_axis_tlast ? HEADER : phase_d;
            header_pos_q <= s_axis_tlast ? 0 : header_pos_d;
            session_q <= s_axis_tlast ? 0 : session_d;
            sequence_q <= s_axis_tlast ? 0 : sequence_d;
            count_q <= s_axis_tlast ? 0 : count_d;
            blocks_q <= blocks_d;
            length_q <= length_d;
            remaining_q <= remaining_d;
            body_pos_q <= body_pos_d;
            type_q <= type_d;
            quantity_q <= quantity_d;
            error_q <= s_axis_tlast ? ERR_NONE : error_d;
            locate_q <= locate_d;
            timestamp_q <= timestamp_d;
            order_id_q <= order_id_d;
            price_q <= price_d;
            buy_q <= buy_d;
            extra_q <= extra_d;
        end
    end
endmodule
