`timescale 1ns/1ps

// One ITCH locate per instance. Clear starts a new, known-empty book. The
// caller publishes the working quotes only after retiring the whole packet.
module nexus_itch_book #(
    parameter integer ORDER_BITS = 8,
    parameter integer PRICE_BITS = 8
) (
    input wire clk, rst_n, clear,
    input wire [15:0] cfg_locate,
    input wire [31:0] cfg_base_price,
    input wire [319:0] s_record,
    input wire s_valid,
    output wire s_ready, idle,
    output reg [3:0] fault,
    output reg bid_valid, ask_valid,
    output reg [31:0] bid_price, ask_price,
    output reg [63:0] bid_qty, ask_qty
);
    localparam integer SET_BITS = ORDER_BITS - 1;
    localparam integer SETS = 1 << SET_BITS;
    localparam integer TICKS = 1 << PRICE_BITS;
    localparam integer OFFSET_BITS = (PRICE_BITS + 1) / 2;
    localparam integer GROUP_BITS = PRICE_BITS - OFFSET_BITS;
    localparam integer GROUP_SIZE = 1 << OFFSET_BITS;
    localparam integer GROUPS = 1 << GROUP_BITS;
    localparam integer ORDER_ROW_BITS = 64 + 1 + PRICE_BITS + 32;
    // At most 2**ORDER_BITS orders of UINT32_MAX shares can rest at a level.
    localparam integer QUANTITY_BITS = 32 + ORDER_BITS;
    if (ORDER_BITS < 2 || ORDER_BITS > 16 || PRICE_BITS < 2 || PRICE_BITS > 16)
        initial $fatal(1, "Book address widths must be between 2 and 16");

    localparam [2:0] READY = 0, LOOKUP = 1, REPLACE_LOOKUP = 2,
                     ADJUST_SOURCE = 3, INCREASE = 4,
                     READ_BEST = 5, PUBLISH_BEST = 6;
    localparam [3:0] BAD_ORDER = 1, SET_FULL = 2, OUTSIDE_WINDOW = 3;
    reg [2:0] state;
    reg configured;
    reg [15:0] locate;
    reg [31:0] base_price;
    assign idle = state == READY;
    assign s_ready = rst_n && !clear && configured && idle;

    // Fold every ID bit into the set address. Each way compares the full tag.
    function automatic [SET_BITS-1:0] order_set(input [63:0] id);
        integer i;
        begin
            order_set = 0;
            for (i = 0; i < 64; i = i + 1)
                order_set[i % SET_BITS] = order_set[i % SET_BITS] ^ id[i];
        end
    endfunction

    wire [63:0] input_id = s_record[63:0];
    wire [7:0] input_type = s_record[119:112];
    wire [31:0] input_price = s_record[159:128];
    wire [31:0] input_qty = s_record[191:160];
    wire [63:0] input_extra = s_record[255:192];
    wire [31:0] input_tick = input_price - base_price;
    wire input_add = input_type == "A" || input_type == "F";
    wire input_replace = input_type == "U";
    wire input_reduction = input_type == "D" || input_type == "E" ||
                           input_type == "X" || input_type == "C";
    wire input_format_ok = s_record[127:120] == 2 && s_record[287:273] == 0 &&
                           s_record[319:304] == 0 && (input_type == "D") == (input_qty == 0) &&
                           ((input_type == "A" && input_extra == 0) ||
                            (input_type == "F" && input_extra[63:32] == 0) ||
                            (input_replace && !s_record[272] && input_id != input_extra) ||
                            (input_reduction && !s_record[272] && input_extra == 0 &&
                             (input_type == "C" || input_price == 0)));
    wire input_in_window = input_price >= base_price && input_tick[31:PRICE_BITS] == 0;
    wire take_local = s_valid && s_ready && fault == 0 && s_record[271:256] == locate;

    reg [63:0] id, replacement;
    reg [31:0] price, qty;
    reg [PRICE_BITS-1:0] tick;
    reg add_order, replace_order, delete_order, buy;
    reg removed_best;
    // A same-price replacement can increase the resting total.
    reg signed [32:0] shares_to_remove;

    typedef struct packed {
        logic [63:0] id;
        logic buy;
        logic [PRICE_BITS-1:0] tick;
        logic [31:0] qty;
    } order_t;
    reg [SETS-1:0] live0, live1;
    order_t row0, row1;
    reg [SET_BITS-1:0] read_set;
    wire [63:0] key = state == REPLACE_LOOKUP ? replacement : id;
    wire hit0 = live0[read_set] && row0.id == key;
    wire hit1 = live1[read_set] && row1.id == key;
    wire hit = hit0 || hit1;
    wire full_set = live0[read_set] && live1[read_set];
    order_t resting;
    assign resting = hit0 ? row0 : row1;

    wire inserting = (state == LOOKUP && add_order) || state == REPLACE_LOOKUP;
    wire removing = state == LOOKUP && !add_order && hit;
    wire erase_slot = removing && (delete_order || replace_order || qty == resting.qty);
    wire insert_slot = inserting && !hit && !full_set;
    wire partial_fill = removing && !delete_order && !replace_order && qty < resting.qty;
    wire write_way = inserting ? live0[read_set] : hit1;
    order_t write_order;
    assign write_order = inserting ? {key, buy, tick, qty} :
                                     {resting.id, resting.buy, resting.tick, resting.qty - qty};
    wire read_replacement = state == LOOKUP && replace_order && hit;
    wire [SET_BITS-1:0] rd_set_addr = order_set(read_replacement ? replacement : input_id);
    // Wide data RAMs have synchronous ports and no reset. Resetting only the
    // validity maps prevents stale RAM contents from becoming visible again.
    for (genvar way = 0; way < 2; way = way + 1) begin : orders
        (* ram_style = "block" *) reg [ORDER_ROW_BITS-1:0] ram [0:SETS-1];
        order_t q;
        always @(posedge clk) begin
            if (take_local || read_replacement) q <= ram[rd_set_addr];
            if ((insert_slot || partial_fill) && write_way == 1'(way))
                ram[read_set] <= write_order;
        end
        if (way == 0) assign row0 = q;
        else assign row1 = q;
    end
    always @(posedge clk) begin
        if (take_local || read_replacement) read_set <= rd_set_addr;
    end
    always @(posedge clk) begin
        if (clear) begin
            live0 <= 0;
            live1 <= 0;
        end else if (erase_slot || insert_slot) begin
            if (write_way) live1[read_set] <= insert_slot;
            else live0[read_set] <= insert_slot;
        end
    end

    // Group summaries bound the priority encoder depth when the best level
    // vanishes. A surviving best and ordinary adds bypass both priority stages.
    reg [TICKS-1:0] occupied [0:1];
    reg [GROUPS-1:0] groups [0:1];
    reg [GROUP_BITS-1:0] best_group;
    function automatic [GROUP_BITS-1:0] pick_group(input [GROUPS-1:0] mask, input highest);
        integer i;
        begin
            pick_group = 0;
            for (i = 0; i < GROUPS; i = i + 1)
                if (mask[highest ? i : GROUPS-1-i])
                    pick_group = GROUP_BITS'(highest ? i : GROUPS-1-i);
        end
    endfunction
    function automatic [OFFSET_BITS-1:0] pick_offset(input [GROUP_SIZE-1:0] mask, input highest);
        integer i;
        begin
            pick_offset = 0;
            for (i = 0; i < GROUP_SIZE; i = i + 1)
                if (mask[highest ? i : GROUP_SIZE-1-i])
                    pick_offset = OFFSET_BITS'(highest ? i : GROUP_SIZE-1-i);
        end
    endfunction
    wire [GROUP_SIZE-1:0] best_mask = occupied[buy][best_group * GROUP_SIZE +: GROUP_SIZE];
    wire [PRICE_BITS-1:0] best_tick = {best_group, pick_offset(best_mask, buy)};

    reg [PRICE_BITS:0] level_addr;
    reg [QUANTITY_BITS-1:0] level_data;
    wire [PRICE_BITS-1:0] level_tick = level_addr[PRICE_BITS-1:0];
    wire level_buy = level_addr[PRICE_BITS];
    wire [GROUP_BITS-1:0] level_group = level_tick[PRICE_BITS-1:OFFSET_BITS];
    wire [OFFSET_BITS-1:0] level_offset = level_tick[OFFSET_BITS-1:0];
    wire [GROUP_SIZE-1:0] level_mask = occupied[level_buy][level_group * GROUP_SIZE +: GROUP_SIZE];
    wire [GROUP_SIZE-1:0] other_ticks = level_mask & ~(GROUP_SIZE'(1) << level_offset);
    // Select the next group in parallel with the level write. A depleted
    // group leaves the search mask, a replacement destination enters it.
    wire [GROUPS-1:0] group_bit = GROUPS'(1) << level_group;
    wire [GROUPS-1:0] search_groups = state == INCREASE ? groups[level_buy] | group_bit :
                                                        groups[level_buy] & ~group_bit;
    wire [GROUP_BITS-1:0] next_group = pick_group(search_groups, level_buy);
    wire same_tick = level_tick == tick;
    wire [QUANTITY_BITS-1:0] current_qty = level_mask[level_offset] ? level_data : '0;
    wire [QUANTITY_BITS-1:0] debit = QUANTITY_BITS'(shares_to_remove);
    wire [QUANTITY_BITS-1:0] updated_qty = state == INCREASE ? current_qty + QUANTITY_BITS'(qty) :
                                                              current_qty - debit;
    wire level_survives = state == INCREASE || current_qty != debit;
    wire [PRICE_BITS:0] rd_level_addr = state == READ_BEST ? {buy, best_tick} :
                                        state == LOOKUP && !add_order ? {resting.buy, resting.tick} :
                                        {buy, tick};
    // Only a move between different ticks needs a second level read.
    wire read_level = (state == LOOKUP && !replace_order) ||
                      (state == ADJUST_SOURCE && replace_order && !same_tick) ||
                      state == READ_BEST || read_replacement;
    wire update_level = state == INCREASE || state == ADJUST_SOURCE;
    (* ram_style = "block" *) reg [QUANTITY_BITS-1:0] level_ram [0:2*TICKS-1];
    always @(posedge clk) begin
        if (read_level) begin
            level_data <= level_ram[rd_level_addr];
            level_addr <= rd_level_addr;
        end
        if (update_level) level_ram[level_addr] <= updated_qty;
    end
    always @(posedge clk) begin
        if (clear) begin
            occupied[0] <= 0;
            occupied[1] <= 0;
            groups[0] <= 0;
            groups[1] <= 0;
        end else if (update_level) begin
            occupied[level_buy][level_tick] <= level_survives;
            groups[level_buy][level_group] <= level_survives || (|other_ticks);
        end
    end

    wire [31:0] top_price = buy ? bid_price : ask_price;
    wire [31:0] level_price = base_price + 32'(level_tick);
    // All resting prices share one bounded window, so their low bits are unique.
    wire at_best = level_price[PRICE_BITS-1:0] == top_price[PRICE_BITS-1:0];
    task automatic set_quote(input present, input [31:0] px, input [QUANTITY_BITS-1:0] size);
        if (buy) begin
            bid_valid <= present;
            bid_price <= px;
            bid_qty <= 64'(size);
        end else begin
            ask_valid <= present;
            ask_price <= px;
            ask_qty <= 64'(size);
        end
    endtask

    always @(posedge clk) begin
        if (clear) begin
            locate <= cfg_locate;
            base_price <= cfg_base_price;
        end
    end
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            configured <= 0;
            state <= READY;
            fault <= 0;
            bid_valid <= 0;
            ask_valid <= 0;
            bid_price <= 0;
            ask_price <= 0;
            bid_qty <= 0;
            ask_qty <= 0;
        end else if (clear) begin
            configured <= 1;
            state <= READY;
            fault <= 0;
            bid_valid <= 0;
            ask_valid <= 0;
            bid_price <= 0;
            ask_price <= 0;
            bid_qty <= 0;
            ask_qty <= 0;
        end else case (state)
            READY: if (take_local) begin
                if (!input_format_ok) fault <= BAD_ORDER;
                else if ((input_add || input_replace) && !input_in_window) fault <= OUTSIDE_WINDOW;
                else begin
                    id <= input_id;
                    replacement <= input_extra;
                    price <= input_price;
                    tick <= input_tick[PRICE_BITS-1:0];
                    qty <= input_qty;
                    buy <= s_record[272];
                    add_order <= input_add;
                    replace_order <= input_replace;
                    delete_order <= input_type == "D";
                    state <= LOOKUP;
                end
            end
            LOOKUP, REPLACE_LOOKUP: begin
                if (inserting) begin
                    if (hit || full_set) begin
                        fault <= hit ? BAD_ORDER : SET_FULL;
                        state <= READY;
                    end else if (replace_order && same_tick) begin
                        // Fold both legs into one level write after validating the new reference.
                        shares_to_remove <= shares_to_remove - $signed({1'b0, qty});
                        state <= qty == shares_to_remove[31:0] ? READY : ADJUST_SOURCE;
                    end else state <= replace_order ? ADJUST_SOURCE : INCREASE;
                end else if (!hit || (!replace_order && qty > resting.qty)) begin
                    fault <= BAD_ORDER;
                    state <= READY;
                end else begin
                    buy <= resting.buy;
                    shares_to_remove <= $signed({1'b0, (delete_order || replace_order) ? resting.qty : qty});
                    // Releasing the source slot before the second probe also
                    // permits a rename in a full set. Any failure requires clear.
                    state <= replace_order ? REPLACE_LOOKUP : ADJUST_SOURCE;
                end
            end
            ADJUST_SOURCE: begin
                if (at_best && level_survives)
                    set_quote(1, top_price, updated_qty);
                if (replace_order && !same_tick) begin
                    removed_best <= at_best && !level_survives;
                    state <= INCREASE;
                end else if (!at_best || level_survives) state <= READY;
                else if (!(|other_ticks) && search_groups == 0) begin
                    set_quote(0, 0, 0);
                    state <= READY;
                end else begin
                    best_group <= (|other_ticks) ? level_group : next_group;
                    state <= READ_BEST;
                end
            end
            INCREASE: begin
                // The old quote can still be present while a replacement moves the sole order.
                if (groups[level_buy] == 0 || (buy ? price >= top_price : price <= top_price)) begin
                    set_quote(1, price, updated_qty);
                    state <= READY;
                end else if (replace_order && removed_best) begin
                    best_group <= next_group;
                    state <= READ_BEST;
                end else state <= READY;
            end
            READ_BEST: state <= PUBLISH_BEST;
            PUBLISH_BEST: begin
                set_quote(1, level_price, level_data);
                state <= READY;
            end
            default: begin
                state <= READY;
                fault <= BAD_ORDER;
            end
        endcase
    end
endmodule
