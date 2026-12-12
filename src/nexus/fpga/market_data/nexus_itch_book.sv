`timescale 1ns/1ps

// One ITCH locate per instance. Clear starts a new, known-empty book. The
// caller publishes the working quotes only after retiring the whole packet.
module nexus_itch_book #(
    parameter integer ORDER_BITS = 8,
    parameter integer PRICE_BITS = 8,
    parameter bit SPARSE = 0
) (
    input wire clk, rst_n, clear,
    input wire [15:0] cfg_locate,
    input wire [31:0] cfg_base_price,
    input wire [319:0] s_record,
    input wire s_valid,
    output wire s_ready, idle,
    output reg [3:0] fault,
    output wire bid_valid, ask_valid,
    output wire [31:0] bid_price, ask_price,
    output wire [63:0] bid_qty, ask_qty
);
    localparam integer SET_BITS = ORDER_BITS - 1;
    localparam integer SETS = 1 << SET_BITS;
    localparam integer TICKS = 1 << PRICE_BITS;
    localparam integer OFFSET_BITS = (PRICE_BITS + 1) / 2;
    localparam integer GROUP_BITS = PRICE_BITS - OFFSET_BITS;
    localparam integer GROUP_SIZE = 1 << OFFSET_BITS;
    localparam integer GROUPS = 1 << GROUP_BITS;
    localparam integer KEY_BITS = SPARSE ? 32 : PRICE_BITS;
    localparam integer ORDER_ROW_BITS = 64 + 1 + KEY_BITS + 32;
    // The dense profile has 2**ORDER_BITS orders. Two extra bits cover
    // eight additional sparse slots even at the smallest supported width.
    localparam integer QUANTITY_BITS = 32 + ORDER_BITS;
    if (ORDER_BITS < 2 || ORDER_BITS > 16 || PRICE_BITS < 2 || PRICE_BITS > 16)
        initial $fatal(1, "Book address widths must be between 2 and 16");

    localparam [2:0] READY = 0, LOOKUP = 1, REPLACE_LOOKUP = 2,
                     ADJUST_SOURCE = 3, INCREASE = 4,
                     READ_BEST = 5, PUBLISH_BEST = 6, WAIT_LEVEL = 7;
    localparam [3:0] BAD_ORDER = 1, SET_FULL = 2, OUTSIDE_WINDOW = 3, LEVELS_FULL = 4;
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

    // A second projection separates adjacent folded chunks of the reference.
    function automatic [SET_BITS-1:0] alternate_set(input [63:0] value);
        integer i;
        begin
            alternate_set = 0;
            for (i = 0; i < 64; i = i + 1)
                alternate_set[(i + i / SET_BITS) % SET_BITS] =
                    alternate_set[(i + i / SET_BITS) % SET_BITS] ^ value[i];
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
    wire input_in_window = input_price >= base_price && (SPARSE || input_tick[31:PRICE_BITS] == 0);
    wire take_local = s_valid && s_ready && fault == 0 && s_record[271:256] == locate;

    reg [63:0] id, replacement;
    reg [31:0] price, qty;
    reg [KEY_BITS-1:0] tick;
    reg add_order, replace_order, delete_order, buy;
    reg removed_best;
    // A same-price replacement can increase the resting total.
    reg signed [32:0] shares_to_remove;

    typedef struct packed {
        logic [63:0] id;
        logic buy;
        logic [KEY_BITS-1:0] tick;
        logic [31:0] qty;
    } order_t;
    reg [SETS-1:0] live0, live1;
    order_t row0, row1;
    reg [SET_BITS-1:0] read_set, read_alt;
    wire [63:0] key = state == REPLACE_LOOKUP ? replacement : id;
    wire hit0 = live0[read_set] && row0.id == key;
    wire hit1 = live1[read_alt] && row1.id == key;
    wire reserve_hit, reserve_full;
    order_t reserve_order;
    wire hit = hit0 || hit1 || reserve_hit;
    wire both_busy = live0[read_set] && live1[read_alt];
    wire full_set = both_busy && reserve_full;
    order_t resting;
    assign resting = hit0 ? row0 : hit1 ? row1 : reserve_order;

    wire inserting = (state == LOOKUP && add_order) || state == REPLACE_LOOKUP;
    wire removing = state == LOOKUP && !add_order && hit;
    wire erase_slot = removing && (delete_order || replace_order || qty == resting.qty);
    wire insert_slot = inserting && !hit && !full_set;
    wire partial_fill = removing && !delete_order && !replace_order && qty < resting.qty;
    wire write_way = inserting ? live0[read_set] : hit1;
    wire use_reserve = inserting ? both_busy : reserve_hit;
    order_t write_order;
    assign write_order = inserting ? {key, buy, tick, qty} :
                                     {resting.id, resting.buy, resting.tick, resting.qty - qty};
    wire read_replacement = state == LOOKUP && replace_order && hit;
    wire [63:0] lookup_id = read_replacement ? replacement : input_id;
    wire [SET_BITS-1:0] rd_set_addr = order_set(lookup_id);
    wire [SET_BITS-1:0] rd_alt_addr = SPARSE ? alternate_set(lookup_id) : rd_set_addr;

    // Every lookup checks the small overflow CAM, including after a bank slot
    // has been reclaimed. Entries leave the CAM only on deletion or replace.
    if (SPARSE) begin : overflow
        localparam integer SLOTS = 8;
        reg [SLOTS-1:0] valid;
        reg [ORDER_ROW_BITS-1:0] entries [0:SLOTS-1];
        wire [SLOTS-1:0] match_mask;
        for (genvar n = 0; n < SLOTS; n = n + 1)
            assign match_mask[n] = valid[n] && entries[n][ORDER_ROW_BITS-1 -: 64] == key;
        reg [2:0] index;
        always @* begin
            index = 0;
            for (integer n = 0; n < SLOTS; n = n + 1)
                if (inserting ? !valid[n] : match_mask[n]) index = 3'(n);
        end
        assign reserve_hit = |match_mask;
        assign reserve_full = &valid;
        assign reserve_order = entries[index];
        always @(posedge clk) begin
            if (clear) valid <= 0;
            else if (use_reserve && (erase_slot || insert_slot)) valid[index] <= insert_slot;
            if (use_reserve && (insert_slot || partial_fill)) entries[index] <= write_order;
        end
    end else begin : no_overflow
        assign reserve_hit = 0;
        assign reserve_full = 1;
        assign reserve_order = '0;
    end

    // Wide data RAMs have synchronous ports and no reset. Resetting only the
    // validity maps prevents stale RAM contents from becoming visible again.
    for (genvar way = 0; way < 2; way = way + 1) begin : orders
        (* ram_style = "block" *) reg [ORDER_ROW_BITS-1:0] ram [0:SETS-1];
        order_t q;
        always @(posedge clk) begin
            if (take_local || read_replacement) q <= ram[way == 0 ? rd_set_addr : rd_alt_addr];
            if (!use_reserve && (insert_slot || partial_fill) && write_way == 1'(way))
                ram[way == 0 ? read_set : read_alt] <= write_order;
        end
        if (way == 0) assign row0 = q;
        else assign row1 = q;
    end
    always @(posedge clk) begin
        if (take_local || read_replacement) begin
            read_set <= rd_set_addr;
            read_alt <= rd_alt_addr;
        end
    end
    always @(posedge clk) begin
        if (clear) begin
            live0 <= 0;
            live1 <= 0;
        end else if (!use_reserve && (erase_slot || insert_slot)) begin
            if (write_way) live1[read_alt] <= insert_slot;
            else live0[read_set] <= insert_slot;
        end
    end

    reg dense_bid_valid, dense_ask_valid;
    reg [31:0] dense_bid_price, dense_ask_price;
    reg [63:0] dense_bid_qty, dense_ask_qty;
    reg [31:0] previous_price;
    wire level_done, level_full;
    wire rename_only = replace_order && previous_price == price && shares_to_remove[31:0] == qty;
    if (SPARSE) begin : sparse_prices
        // A move starts only once both references have passed validation.
        wire reduction = removing && !replace_order && qty <= resting.qty;
        wire [31:0] removed = delete_order ? resting.qty : qty;
        nexus_sparse_levels #(.PRICE_BITS(PRICE_BITS), .QUANTITY_BITS(QUANTITY_BITS + 2)) levels (
            .clk(clk), .rst_n(rst_n), .clear(clear), .start(reduction || (insert_slot && !rename_only)),
            .side(reduction ? resting.buy : buy), .decrease(!add_order),
            .increase(add_order || replace_order),
            .old_price(replace_order ? previous_price : resting.tick),
            .old_qty(replace_order ? shares_to_remove[31:0] : removed),
            .new_price(price), .new_qty(qty),
            .bid_valid(bid_valid), .ask_valid(ask_valid), .bid_price(bid_price),
            .ask_price(ask_price), .bid_qty(bid_qty), .ask_qty(ask_qty),
            .done(level_done), .full(level_full)
        );
    end else begin : direct_prices
        assign bid_valid = dense_bid_valid;
        assign ask_valid = dense_ask_valid;
        assign bid_price = dense_bid_price;
        assign ask_price = dense_ask_price;
        assign bid_qty = dense_bid_qty;
        assign ask_qty = dense_ask_qty;
        assign level_done = 0;
        assign level_full = 0;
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
    wire same_tick = level_tick == tick[PRICE_BITS-1:0];
    wire [QUANTITY_BITS-1:0] current_qty = level_mask[level_offset] ? level_data : '0;
    wire [QUANTITY_BITS-1:0] debit = QUANTITY_BITS'(shares_to_remove);
    wire [QUANTITY_BITS-1:0] updated_qty = state == INCREASE ? current_qty + QUANTITY_BITS'(qty) :
                                                              current_qty - debit;
    wire level_survives = state == INCREASE || current_qty != debit;
    wire [PRICE_BITS:0] rd_level_addr = state == READ_BEST ? {buy, best_tick} :
                                        state == LOOKUP && !add_order ? {resting.buy, resting.tick[PRICE_BITS-1:0]} :
                                        {buy, tick[PRICE_BITS-1:0]};
    // Only a move between different ticks needs a second level read.
    wire read_level = !SPARSE && ((state == LOOKUP && !replace_order) ||
                      (state == ADJUST_SOURCE && replace_order && !same_tick) ||
                      state == READ_BEST || read_replacement);
    wire update_level = !SPARSE && (state == INCREASE || state == ADJUST_SOURCE);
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

    wire [31:0] top_price = buy ? dense_bid_price : dense_ask_price;
    wire [31:0] level_price = base_price + 32'(level_tick);
    // All resting prices share one bounded window, so their low bits are unique.
    wire at_best = level_price[PRICE_BITS-1:0] == top_price[PRICE_BITS-1:0];
    task automatic set_quote(input present, input [31:0] px, input [QUANTITY_BITS-1:0] size);
        if (buy) begin
            dense_bid_valid <= present;
            dense_bid_price <= px;
            dense_bid_qty <= 64'(size);
        end else begin
            dense_ask_valid <= present;
            dense_ask_price <= px;
            dense_ask_qty <= 64'(size);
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
            dense_bid_valid <= 0;
            dense_ask_valid <= 0;
            dense_bid_price <= 0;
            dense_ask_price <= 0;
            dense_bid_qty <= 0;
            dense_ask_qty <= 0;
        end else if (clear) begin
            configured <= 1;
            state <= READY;
            fault <= 0;
            dense_bid_valid <= 0;
            dense_ask_valid <= 0;
            dense_bid_price <= 0;
            dense_ask_price <= 0;
            dense_bid_qty <= 0;
            dense_ask_qty <= 0;
        end else case (state)
            READY: if (take_local) begin
                if (!input_format_ok) fault <= BAD_ORDER;
                else if ((input_add || input_replace) && !input_in_window) fault <= OUTSIDE_WINDOW;
                else begin
                    id <= input_id;
                    replacement <= input_extra;
                    price <= input_price;
                    tick <= KEY_BITS'(SPARSE ? input_price : input_tick);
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
                    end else if (SPARSE) state <= rename_only ? READY : WAIT_LEVEL;
                    else if (replace_order && same_tick) begin
                        // Fold both legs into one level write after validating the new reference.
                        shares_to_remove <= shares_to_remove - $signed({1'b0, qty});
                        state <= qty == shares_to_remove[31:0] ? READY : ADJUST_SOURCE;
                    end else state <= replace_order ? ADJUST_SOURCE : INCREASE;
                end else if (!hit || (!replace_order && qty > resting.qty)) begin
                    fault <= BAD_ORDER;
                    state <= READY;
                end else begin
                    buy <= resting.buy;
                    previous_price <= 32'(resting.tick);
                    shares_to_remove <= $signed({1'b0, (delete_order || replace_order) ? resting.qty : qty});
                    // Releasing the source slot before the second probe also
                    // permits a rename in a full set. Any failure requires clear.
                    state <= replace_order ? REPLACE_LOOKUP : SPARSE ? WAIT_LEVEL : ADJUST_SOURCE;
                end
            end
            WAIT_LEVEL: if (level_done) begin
                if (level_full) fault <= LEVELS_FULL;
                state <= READY;
            end
            ADJUST_SOURCE: if (!SPARSE) begin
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
            INCREASE: if (!SPARSE) begin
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


// Prices are not quantised. Each side owns 2**PRICE_BITS active slots, striped
// across synchronous RAM banks. A row probe compares all tags in parallel.
module nexus_sparse_levels #(
    parameter integer PRICE_BITS = 8,
    parameter integer QUANTITY_BITS = 46
) (
    input wire clk, rst_n, clear, start, side, decrease, increase,
    input wire [31:0] old_price, old_qty, new_price, new_qty,
    output reg bid_valid, ask_valid,
    output reg [31:0] bid_price, ask_price,
    output reg [63:0] bid_qty, ask_qty,
    output wire done, full
);
    localparam integer WAY_BITS = PRICE_BITS >= 4 ? 3 : 1;
    localparam integer WAYS = 1 << WAY_BITS;
    localparam integer ROW_BITS = PRICE_BITS - WAY_BITS;
    localparam integer ROWS = 1 << ROW_BITS;
    localparam integer WORD_BITS = 32 + QUANTITY_BITS;
    localparam [2:0] IDLE = 0, PROBE = 1, SECOND_LEG = 2, SCAN_START = 3, SCAN = 4;
    if (PRICE_BITS < 2 || PRICE_BITS > 16 || QUANTITY_BITS > 64 || QUANTITY_BITS < 32)
        initial $fatal(1, "Unsupported sparse level width");

    function automatic [ROW_BITS-1:0] hash_price(input [31:0] value);
        integer i;
        begin
            hash_price = 0;
            for (i = 0; i < 32; i = i + 1)
                hash_price[i % ROW_BITS] = hash_price[i % ROW_BITS] ^ value[i];
        end
    endfunction

    reg [2:0] state;
    reg buy, move_pending, reselect;
    reg [31:0] price, subtract_qty, add_qty, destination, destination_qty;
    reg [ROW_BITS-1:0] row, home;
    reg [WAYS-1:0] valid [0:2*ROWS-1];
    reg [PRICE_BITS:0] live_count [0:1];
    // Track a conservative upper bound on the displacement from each home.
    // Reclaim the bound when its last displaced tag is deleted.
    reg [PRICE_BITS:0] displaced [0:2*ROWS-1];
    reg [ROW_BITS-1:0] reach [0:2*ROWS-1];
    reg have_hole;
    reg [ROW_BITS-1:0] hole_row;
    reg [WAY_BITS-1:0] hole_way;
    wire [ROW_BITS-1:0] next_row = row + 1'b1;
    wire [ROW_BITS:0] address = {buy, row};
    wire [ROW_BITS:0] origin = {buy, home};
    wire [WAYS-1:0] live = valid[address];
    wire [WORD_BITS-1:0] words [0:WAYS-1];
    wire [WAYS-1:0] hit_mask;
    for (genvar w = 0; w < WAYS; w = w + 1)
        assign hit_mask[w] = live[w] && words[w][31:0] == price;

    reg [WAY_BITS-1:0] hit_way, free_way;
    always @* begin
        hit_way = 0;
        free_way = 0;
        for (integer w = 0; w < WAYS; w = w + 1) begin
            if (hit_mask[w]) hit_way = WAY_BITS'(w);
            if (!live[w]) free_way = WAY_BITS'(w);
        end
    end

    wire hit = |hit_mask;
    wire room = have_hole || !(&live);
    // Modular subtraction counts rows visited even when the probe wraps.
    // A hole before the furthest possible match cannot prove absence.
    wire [ROW_BITS-1:0] distance = row - home;
    wire advance = state == PROBE && !hit && next_row != home &&
                   (!room || distance < reach[origin]);
    wire resolve = state == PROBE && !advance;
    assign full = resolve && !hit && !room;
    wire write_level = resolve && !full;
    wire [ROW_BITS:0] write_addr = hit || !have_hole ? address : {buy, hole_row};
    wire [ROW_BITS-1:0] write_distance = write_addr[ROW_BITS-1:0] - home;
    wire [WAY_BITS-1:0] write_way = hit ? hit_way : have_hole ? hole_way : free_way;
    wire [QUANTITY_BITS-1:0] current = hit ? words[hit_way][WORD_BITS-1:32] : '0;
    wire [QUANTITY_BITS-1:0] updated = current - QUANTITY_BITS'(subtract_qty)
                                              + QUANTITY_BITS'(add_qty);
    wire empty = updated == 0;
    wire [31:0] first_price = decrease ? old_price : new_price;
    wire [ROW_BITS-1:0] first_row = hash_price(first_price);
    wire [ROW_BITS-1:0] second_row = hash_price(destination);
    wire read_level = start || advance || state == SECOND_LEG || state == SCAN_START ||
                      (state == SCAN && !(&row));
    wire [ROW_BITS:0] read_addr = start ? {side, first_row} :
                                    state == SECOND_LEG ? {buy, second_row} :
                                    state == SCAN_START ? {buy, {ROW_BITS{1'b0}}} :
                                    {buy, next_row};

    for (genvar bank = 0; bank < WAYS; bank = bank + 1) begin : levels
        (* ram_style = "block" *) reg [WORD_BITS-1:0] level_ram [0:2*ROWS-1];
        reg [WORD_BITS-1:0] data;
        always @(posedge clk) begin
            if (read_level) data <= level_ram[read_addr];
            if (write_level && write_way == WAY_BITS'(bank))
                level_ram[write_addr] <= {updated, price};
        end
        assign words[bank] = data;
    end

    always @(posedge clk) begin
        if (clear) begin
            for (integer i = 0; i < 2*ROWS; i = i + 1) begin
                valid[i] <= 0;
                displaced[i] <= 0;
                reach[i] <= 0;
            end
            live_count[0] <= 0;
            live_count[1] <= 0;
        end else if (write_level) begin
            valid[write_addr][write_way] <= !empty;
            if (!hit || empty) begin
                live_count[buy] <= empty ? live_count[buy] - 1'b1 : live_count[buy] + 1'b1;
                if (write_addr != origin) begin
                    displaced[origin] <= empty ? displaced[origin] - 1'b1 : displaced[origin] + 1'b1;
                    if (empty && displaced[origin] == 1) reach[origin] <= 0;
                    else if (!empty && write_distance > reach[origin]) reach[origin] <= write_distance;
                end
            end
        end
    end

    // Each candidate carries validity, quantity and the full unsigned price.
    // A balanced reduction compares one complete row per scan cycle.
    function automatic [WORD_BITS:0] better(
        input [WORD_BITS:0] a, b, input highest);
        begin
            if (!a[WORD_BITS]) better = b;
            else if (!b[WORD_BITS]) better = a;
            else if (highest ? a[31:0] > b[31:0] : a[31:0] < b[31:0]) better = a;
            else better = b;
        end
    endfunction
    wire [WORD_BITS:0] tree [1:2*WAYS-1];
    for (genvar leaf = 0; leaf < WAYS; leaf = leaf + 1)
        assign tree[WAYS + leaf] = {live[leaf], words[leaf]};
    for (genvar node = 1; node < WAYS; node = node + 1)
        assign tree[node] = better(tree[2*node], tree[2*node+1], buy);
    reg [WORD_BITS:0] best;
    wire [WORD_BITS:0] winner = better(best, tree[1], buy);

    wire top_valid = buy ? bid_valid : ask_valid;
    wire [31:0] top = buy ? bid_price : ask_price;
    wire wins = !top_valid || (buy ? price >= top : price <= top);
    wire lost_best = empty && price == top && live_count[buy] > 1;
    wire rescan = lost_best || (reselect && !wins);
    assign done = full || (write_level && !move_pending && !rescan) ||
                  (state == SCAN && (&row));

    task automatic publish(input [31:0] px, input [QUANTITY_BITS-1:0] size);
        if (buy) begin
            bid_valid <= size != 0;
            bid_price <= size != 0 ? px : 0;
            bid_qty <= 64'(size);
        end else begin
            ask_valid <= size != 0;
            ask_price <= size != 0 ? px : 0;
            ask_qty <= 64'(size);
        end
    endtask

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= IDLE;
            bid_valid <= 0;
            ask_valid <= 0;
            bid_price <= 0;
            ask_price <= 0;
            bid_qty <= 0;
            ask_qty <= 0;
        end else if (clear) begin
            state <= IDLE;
            bid_valid <= 0;
            ask_valid <= 0;
            bid_price <= 0;
            ask_price <= 0;
            bid_qty <= 0;
            ask_qty <= 0;
        end else case (state)
            IDLE: if (start) begin
                buy <= side;
                move_pending <= decrease && increase && old_price != new_price;
                reselect <= 0;
                destination <= new_price;
                destination_qty <= new_qty;
                price <= first_price;
                subtract_qty <= decrease ? old_qty : 0;
                add_qty <= increase && (!decrease || old_price == new_price) ? new_qty : 0;
                row <= first_row;
                home <= first_row;
                have_hole <= 0;
                state <= PROBE;
            end
            PROBE: begin
                if (advance) begin
                    if (!have_hole && !(&live)) begin
                        have_hole <= 1;
                        hole_row <= row;
                        hole_way <= free_way;
                    end
                    row <= next_row;
                end else if (full) state <= IDLE;
                else begin
                    // Keep the prior best private while a move is pending.
                    if (wins && !lost_best) publish(price, updated);
                    if (move_pending) begin
                        reselect <= lost_best;
                        state <= SECOND_LEG;
                    end else state <= rescan ? SCAN_START : IDLE;
                end
            end
            SECOND_LEG: begin
                // Separate the write and next read even when both hash to
                // the same row. No vendor-specific RAM collision mode is used.
                move_pending <= 0;
                price <= destination;
                subtract_qty <= 0;
                add_qty <= destination_qty;
                row <= second_row;
                home <= second_row;
                have_hole <= 0;
                state <= PROBE;
            end
            SCAN_START: begin
                best <= 0;
                row <= 0;
                state <= SCAN;
            end
            SCAN: begin
                if (&row) begin
                    publish(winner[31:0], winner[WORD_BITS-1:32]);
                    state <= IDLE;
                end else begin
                    best <= winner;
                    row <= next_row;
                end
            end
            default: state <= IDLE;
        endcase
    end
endmodule
