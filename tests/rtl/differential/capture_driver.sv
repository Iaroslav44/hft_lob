`timescale 1ns/1ps

// File-driven simulation only. Capture bytes are passed unchanged to the DUT;
// the independent host reference receives the same capture file.
module capture_driver #(parameter integer MAX_PACKET_BYTES = 2048, parameter bit STREAMING = 0,
                        parameter bit REDUNDANT = 0, parameter integer EVENT_VERSION = 1);
    localparam integer RECORD_BYTES = EVENT_VERSION == 2 ? 40 : 32;
    localparam integer MAX_RECORDS = 1 + MAX_PACKET_BYTES / (EVENT_VERSION == 2 ? 21 : 38);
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
    wire queue_current;
    reg selected_port = 0, damage_copy = 0;
    if (REDUNDANT) begin : dual
        wire [1:0] input_ready;
        assign s_axis_tready = input_ready[selected_port];
        assign decoder_reject = 0;
        nexus_ab_mold_ingress #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES),
                                .GAP_WAIT_CYCLES(MAX_PACKET_BYTES/4 + 32), .EVENT_VERSION(EVENT_VERSION)) dut (
            .s_axis_tdata({2{s_axis_tdata}}), .s_axis_tkeep({2{s_axis_tkeep}}),
            .s_axis_tvalid({selected_port, !selected_port} & {2{s_axis_tvalid}}),
            .s_axis_tlast({2{s_axis_tlast}}), .s_axis_tuser({2{s_axis_tuser}}),
            .s_axis_tready(input_ready), .next_sequence(expected_sequence), .waiting_for_copy(), .caught_up(queue_current), .*
        );
    end else if (STREAMING) begin : stream
        nexus_streaming_mold_ingress #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES), .EVENT_VERSION(EVENT_VERSION)) dut (
            .caught_up(queue_current), .*
        );
    end else begin : buffered
        assign queue_current = !recovery_needed;
        nexus_mold_ingress_with_completion #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES)) dut (.*);
    end

    string capture_path, output_path;
    integer capture_file, output_file, status_file;
    integer status_completion = -1;
    reg status_current;
    integer b0, b1, b2, b3, length, offset, lane, byte_value;
    integer cycle_count = 0, completion_age = 0, record_words = 0;
    integer record_count = 0, total_records = 0, total_completions = 0;
    integer final_stall = 0, packet_count = 0;
    reg active = 0, manual_config = 0, skipped = 0, recovered = 0;
    integer skip_index = -1, skipped_length = 0, saved_length = 0;
    integer records_before_probe, completions_before_probe;
    reg [63:0] retired_sequence;
    reg [63:0] final_sequence;
    integer final_ended;
    reg [7:0] skipped_packet [0:65534];
    reg [7:0] probe_packet [0:65534];
    reg [63:0] record_sequences [0:MAX_RECORDS-1];
    reg [144:0] record_metadata;

    reg [7:0] packet [0:65534];
    reg [7:0] batch [0:MAX_RECORDS*RECORD_BYTES-1];
    reg held_output = 0, held_completion = 0;
    reg [217:0] previous_output;
    wire [217:0] current_output = {m_axis_tdata, m_axis_tkeep, m_axis_tlast,
                                   m_order_session, m_order_sequence, m_order_packet_last};
    reg [255:0] previous_completion;
    wire [255:0] current_completion = {m_completion_session, m_completion_message_count,
        m_completion_record_count, m_completion_first_sequence, m_completion_next_sequence};

    // Sample settled status after retirement, including changes without any new
    // descriptor. The test driver orders these observations with its DMA log.
    always @(negedge clk) begin
        if (active && EVENT_VERSION == 2 &&
            (status_completion != total_completions || status_current !== queue_current)) begin
            if (queue_current !== 0 && queue_current !== 1) $fatal(1, "Unknown publication status");
            $fdisplay(status_file, "%0d %016h %0d", total_completions, retired_sequence, queue_current);
            status_completion = total_completions;
            status_current = queue_current;
        end
    end

    // Stall every final record beat and every completion independently. Offer a
    // conflicting checkpoint while completion is held: it must never be accepted.
    always @(negedge clk) begin
        if (active && !manual_config) begin
            m_axis_tready = (cycle_count % 7 != 0) &&
                            (!m_axis_tvalid || !m_axis_tlast || final_stall >= 4);
            m_completion_ready = completion_age >= 7;
            cfg_valid = m_completion_valid && !m_completion_ready;
        end
    end

    always @(posedge clk) begin
        cycle_count = cycle_count + 1;
        if (cycle_count > 3000000) $fatal(1, "Capture simulation watchdog");
        if (rst_n && active) begin
            if (decoder_reject) $fatal(1, "Validated message rejected by normalizer");
            if (held_output && (!m_axis_tvalid || current_output !== previous_output))
                $fatal(1, "Order output changed under backpressure");
            if (held_completion && (!m_completion_valid || current_completion !== previous_completion))
                $fatal(1, "Completion changed under backpressure");
            held_output = m_axis_tvalid && !m_axis_tready;
            held_completion = m_completion_valid && !m_completion_ready;
            previous_output = current_output;
            previous_completion = current_completion;
            if (m_axis_tvalid && m_axis_tlast && !m_axis_tready) final_stall = final_stall + 1;
            else final_stall = 0;
            if (m_completion_valid) begin
                completion_age = completion_age + 1;
                if ((!STREAMING && !REDUNDANT && s_axis_tready) || cfg_ready || idle || m_axis_tvalid)
                    $fatal(1, "Completion did not retain packet ownership");
                if (record_words != 0 || m_completion_record_count != record_count)
                    $fatal(1, "Completion preceded accepted record payloads");
            end else completion_age = 0;
            if (m_axis_tvalid && m_axis_tready) begin
                if (m_axis_tkeep !== 8'hff || m_axis_tlast != (record_words == RECORD_BYTES/8 - 1))
                    $fatal(1, "Malformed canonical output frame");
                if ((record_count * RECORD_BYTES + record_words * 8 + 7) >= MAX_RECORDS * RECORD_BYTES)
                    $fatal(1, "Unexpected output batch extent");
                if (record_words == 0) begin
                    record_metadata = {m_order_session, m_order_sequence, m_order_packet_last};
                    record_sequences[record_count] = m_order_sequence;
                end else if (record_metadata !== {m_order_session, m_order_sequence, m_order_packet_last})
                    $fatal(1, "Order metadata changed within a record");
                if (m_order_session !== cfg_session)
                    $fatal(1, "Order belongs to an unexpected session");
                for (integer k = 0; k < 8; k = k + 1)
                    batch[record_count * RECORD_BYTES + record_words * 8 + k] = m_axis_tdata[k * 8 +: 8];
                if (m_axis_tlast) begin
                    record_count = record_count + 1;
                    total_records = total_records + 1;
                    record_words = 0;
                end else record_words = record_words + 1;
            end
            if (m_completion_valid && m_completion_ready) begin
                for (integer k = 0; k < record_count; k = k + 1)
                    if (record_sequences[k] < m_completion_first_sequence ||
                        record_sequences[k] >= m_completion_next_sequence ||
                        (k != 0 && record_sequences[k] <= record_sequences[k-1]))
                        $fatal(1, "Order sequence outside its committed packet");
                retired_sequence = m_completion_next_sequence;
                for (integer k = 0; k < 10; k = k + 1)
                    $fwrite(output_file, "%c", m_completion_session[(9-k)*8 +: 8]);
                for (integer k = 0; k < 2; k = k + 1)
                    $fwrite(output_file, "%c", m_completion_message_count[k*8 +: 8]);
                for (integer k = 0; k < 4; k = k + 1)
                    $fwrite(output_file, "%c", m_completion_record_count[k*8 +: 8]);
                for (integer k = 0; k < 8; k = k + 1)
                    $fwrite(output_file, "%c", m_completion_first_sequence[k*8 +: 8]);
                for (integer k = 0; k < 8; k = k + 1)
                    $fwrite(output_file, "%c", m_completion_next_sequence[k*8 +: 8]);
                for (integer k = 0; k < record_count * RECORD_BYTES; k = k + 1)
                    $fwrite(output_file, "%c", batch[k]);
                record_count = 0;
                total_completions = total_completions + 1;
            end
        end
    end

    task automatic drive_packet;
        integer position, byte_lane, extent;
        begin
            // The transport delivers both copies intact. Add a trailing byte to
            // the first Mold payload so that its final framing check rejects it.
            extent = length + (damage_copy ? 1 : 0);
            for (position = 0; position < extent; position = position + 8) begin
                @(negedge clk);
                s_axis_tdata = 0;
                s_axis_tkeep = 0;
                for (byte_lane = 0; byte_lane < 8 && position + byte_lane < extent; byte_lane = byte_lane + 1) begin
                    if (position + byte_lane < length)
                        s_axis_tdata[byte_lane*8 +: 8] = packet[position+byte_lane];
                    s_axis_tkeep[byte_lane] = 1;
                end
                s_axis_tlast = position + 8 >= extent;
                s_axis_tvalid = 1;
                @(posedge clk);
                while (!s_axis_tready) @(posedge clk);
                @(negedge clk);
                s_axis_tvalid = 0;
            end
        end
    endtask

    task automatic send_packet;
        begin
            selected_port = packet_count % 2;
            if (REDUNDANT && {packet[18], packet[19]} != 0 && {packet[18], packet[19]} != 16'hffff) begin
                damage_copy = 1;
                drive_packet();
                damage_copy = 0;
                selected_port = !selected_port;
            end
            drive_packet();
            if (REDUNDANT) begin
                // Preserve the capture's packet boundaries for descriptor-by-descriptor comparison.
                // Overlapping ranges and concurrent arrivals are exercised by tb_ab_ingress.
                @(negedge clk);
                while (!idle) @(negedge clk);
            end
        end
    endtask

    initial begin
        if (!$value$plusargs("CAPTURE=%s", capture_path) ||
            !$value$plusargs("OUTPUT=%s", output_path) ||
            !$value$plusargs("SESSION=%h", cfg_session) ||
            !$value$plusargs("SEQUENCE=%h", cfg_next_sequence) ||
            !$value$plusargs("FINAL_SEQUENCE=%h", final_sequence) ||
            !$value$plusargs("FINAL_ENDED=%d", final_ended))
            $fatal(1, "Missing capture paths or reference session state");
        if (cfg_next_sequence == 0 || final_sequence == 0 || (final_ended != 0 && final_ended != 1))
            $fatal(1, "Invalid reference session state");
        if ($value$plusargs("DROP_PACKET=%d", skip_index)) begin
            if (skip_index < 0) $fatal(1, "Invalid omitted packet index");
        end
        retired_sequence = cfg_next_sequence;
        capture_file = $fopen(capture_path, "rb");
        output_file = $fopen(output_path, "wb");
        if (EVENT_VERSION == 2) begin
            status_file = $fopen($sformatf("%s.freshness", output_path), "w");
            if (!status_file) $fatal(1, "Cannot open publication status log");
        end
        if (!capture_file || !output_file) $fatal(1, "Cannot open capture or output");
        repeat (3) @(negedge clk);
        rst_n = 1;
        cfg_valid = 1;
        @(posedge clk);
        if (!cfg_ready) $fatal(1, "Initial checkpoint was not accepted");
        @(negedge clk);
        cfg_valid = 0;
        active = 1;
        b0 = $fgetc(capture_file);
        while (b0 != -1) begin
            b1 = $fgetc(capture_file);
            b2 = $fgetc(capture_file);
            b3 = $fgetc(capture_file);
            if (b1 < 0 || b2 < 0 || b3 < 0) $fatal(1, "Truncated capture length");
            length = (b0 << 24) | (b1 << 16) | (b2 << 8) | b3;
            if (length < 1 || length > 65535) $fatal(1, "Unsupported capture extent");
            for (offset = 0; offset < length; offset = offset + 1) begin
                byte_value = $fgetc(capture_file);
                if (byte_value < 0) $fatal(1, "Truncated capture payload");
                packet[offset] = byte_value;
            end
            if (packet_count == skip_index) begin
                skipped = 1;
                skipped_length = length;
                for (offset = 0; offset < length; offset = offset + 1)
                    skipped_packet[offset] = packet[offset];
            end else begin
                send_packet();
                if (skipped && !recovered) begin
                    while (!idle) @(negedge clk);
                    if (!recovery_needed || fault_code != 4 || expected_sequence != retired_sequence)
                        $fatal(1, "Omitted packet did not cause a gap at the last completion checkpoint");
                    records_before_probe = total_records;
                    completions_before_probe = total_completions;
                    // A second copy cannot heal the gap or publish any records.
                    send_packet();
                    while (!idle) @(negedge clk);
                    repeat (8) @(negedge clk);
                    if (!recovery_needed || fault_code != 4 ||
                        expected_sequence != retired_sequence ||
                        total_records != records_before_probe || total_completions != completions_before_probe)
                        $fatal(1, "Gap recovery was not sticky and fail-closed");
                    @(negedge clk);
                    manual_config = 1;
                    cfg_next_sequence = retired_sequence;
                    cfg_valid = 1;
                    @(posedge clk);
                    if (!cfg_ready) $fatal(1, "Quiescent checkpoint rearm failed");
                    @(negedge clk);
                    cfg_valid = 0;
                    manual_config = 0;
                    saved_length = length;
                    for (offset = 0; offset < length; offset = offset + 1)
                        probe_packet[offset] = packet[offset];
                    length = skipped_length;
                    for (offset = 0; offset < length; offset = offset + 1)
                        packet[offset] = skipped_packet[offset];
                    send_packet();
                    length = saved_length;
                    for (offset = 0; offset < length; offset = offset + 1)
                        packet[offset] = probe_packet[offset];
                    send_packet();
                    recovered = 1;
                end
            end
            packet_count = packet_count + 1;
            b0 = $fgetc(capture_file);
        end
        // Admission occurs after input TLAST; wait beyond that edge before idle.
        repeat (3) @(negedge clk);
        while (!idle) @(negedge clk);
        repeat (5) @(negedge clk);
        if (record_words != 0 || record_count != 0 || m_completion_valid)
            $fatal(1, "Uncommitted output at end of capture");
        // An empty output stream is also consistent with a disarmed session.
        // Compare both cursors and the gate status with the independent reference.
        if ($test$plusargs("MALFORMED_EXPECT")) begin
            wait (recovery_needed);
            if (total_records != 0 || total_completions != 0 || fault_sequence !== final_sequence ||
                fault_code !== (REDUNDANT ? 4'd4 : 4'd2) || expected_sequence !== final_sequence ||
                retired_sequence !== final_sequence)
                $fatal(1, "Malformed lifecycle packet escaped quarantine");
        end else if (expected_sequence !== final_sequence || retired_sequence !== final_sequence ||
            recovery_needed !== (final_ended == 1) || fault_code !== (final_ended ? 4'd7 : 4'd0) ||
            fault_sequence !== (final_ended ? final_sequence : 64'd0))
            $fatal(1, "Final session state differs: next=%h retired=%h recovery=%b fault=%d at=%h",
                   expected_sequence, retired_sequence, recovery_needed, fault_code, fault_sequence);
        if (skip_index >= 0 && !recovered) $fatal(1, "Requested gap/rearm scenario was not exercised");
        if (recovered) $display("RECOVERY_PASS: omitted packet, sticky gap, checkpoint rearm and retransmission");
        active = 0;
        $fclose(capture_file);
        $fclose(output_file);
        if (EVENT_VERSION == 2) $fclose(status_file);
        $display("CAPTURE_PASS packets=%0d records=%0d completions=%0d", packet_count,
                 total_records, total_completions);
        $finish;
    end
endmodule
