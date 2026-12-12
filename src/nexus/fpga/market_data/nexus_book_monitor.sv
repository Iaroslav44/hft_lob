`timescale 1ns/1ps

// Passive single-clock taps. Snapshot and clear may coincide without
// dropping events on the interval boundary.
module nexus_book_monitor (
    input  wire clk, rst_n, snapshot, clear,
    input  wire [1:0] s_axis_tvalid, s_axis_tready, s_axis_tlast,
    input  wire m_bbo_valid, m_bbo_ready, waiting_for_copy, recovery_needed,
    output wire [63:0] frames_a, frames_b, quotes, stall_cycles,
    output wire [63:0] wait_episodes, fault_episodes
);
    reg waiting_q, recovery_q;
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            waiting_q <= 0;
            recovery_q <= 1;  // The unconfigured channel starts in recovery.
        end else begin
            waiting_q <= waiting_for_copy;
            recovery_q <= recovery_needed;
        end
    end

    wire [5:0] increment = {
        recovery_needed && !recovery_q,
        waiting_for_copy && !waiting_q,
        m_bbo_valid && !m_bbo_ready,
        m_bbo_valid && m_bbo_ready,
        s_axis_tvalid & s_axis_tready & s_axis_tlast
    };
    wire [6*64-1:0] counters;
    for (genvar i = 0; i < 6; i = i + 1) begin : counter
        reg [63:0] live, held;
        always @(posedge clk or negedge rst_n) begin
            if (!rst_n) begin
                live <= 0;
                held <= 0;
            end else begin
                if (snapshot) held <= live;
                if (clear) live <= {63'd0, increment[i]};
                else if (increment[i]) live <= live + 1'b1;
            end
        end
        assign counters[64*i +: 64] = held;
    end
    assign {fault_episodes, wait_episodes, stall_cycles, quotes, frames_b, frames_a} = counters;
endmodule
