# Run from a shell with Vivado on PATH. Set PART to an installed device.
# vivado -mode batch -source fpga/ingress_ooc.tcl -tclargs "$PART" 3.2 build/ooc 2048
#
# Both tops expose the same packet-completion interface. The OOC clock times
# internal synchronous paths. AXI, configuration, completion and reset ports
# have no external delay budget. Pin placement, clock delivery, reset release
# and I/O timing must be checked again in the enclosing board design.
#
# Each top gets a routed checkpoint, utilization, route status and timing
# reports. The Design Timing Summary in timing.rpt contains WNS/TNS/WHS/THS.
# Use the same Vivado release, exact part, clock and packet capacity for both.

proc ingress_worst_slack {clock delay} {
    set path [get_timing_paths -from $clock -to $clock -delay_type $delay -max_paths 1]
    if {[llength $path] != 1} {
        error "Missing constrained internal $delay timing path"
    }
    set slack [get_property SLACK $path]
    if {![string is double -strict $slack] || !($slack > -Inf && $slack < Inf)} {
        error "Invalid $delay slack '$slack'"
    }
    return $slack
}

proc ingress_ooc {sources top part period bytes directory} {
    file mkdir $directory
    set xdc [file join $directory clock.xdc]
    set f [open $xdc w]
    puts $f [format {create_clock -name ingress_clk -period %s [get_ports clk]} $period]
    close $f

    create_project -in_memory -part $part
    source $sources
    read_xdc -mode out_of_context $xdc
    synth_design -mode out_of_context -part $part -top $top -generic MAX_PACKET_BYTES=$bytes
    set clk_port [get_ports -quiet clk]
    if {[llength $clk_port] != 1} {error "Missing clock port on $top"}
    set clock [get_clocks -of_objects $clk_port]
    if {[llength $clock] != 1 || [get_property NAME $clock] ne "ingress_clk"} {
        error "Clock constraint missing on $top/clk"
    }
    opt_design
    place_design
    route_design
    report_route_status -file [file join $directory route_status.rpt]
    report_utilization -file [file join $directory utilization.rpt]
    report_utilization -hierarchical -file [file join $directory utilization_hierarchy.rpt]
    report_timing_summary -delay_type min_max -report_unconstrained -max_paths 10 \
        -file [file join $directory timing.rpt]
    write_checkpoint -force [file join $directory routed.dcp]
    if {![report_route_status -boolean_check ROUTED_FULLY]} {error "$top is not fully routed"}
    set setup [ingress_worst_slack $clock max]
    set hold  [ingress_worst_slack $clock min]
    puts "$top: part=$part period_ns=$period packet_bytes=$bytes WNS_ns=$setup WHS_ns=$hold"
    if {$setup < 0 || $hold < 0} {error "Negative routed slack on $top"}
}

if {$argc < 3 || $argc > 4} {
    error "Usage: vivado -mode batch -source ingress_ooc.tcl -tclargs PART PERIOD_NS OUTPUT_DIR ?MAX_PACKET_BYTES?"
}
lassign $argv part period output packet_bytes
if {![regexp {^[a-zA-Z0-9][a-zA-Z0-9_.-]*$} $part]} {error "Expected an exact part name"}
if {![string is double -strict $period] || !($period > 0 && $period < Inf)} {
    error "Expected a positive finite clock period in ns"
}
set period [expr {double($period)}]
if {$argc == 3} {set packet_bytes 2048}
if {![string is integer -strict $packet_bytes] || $packet_bytes < 24 ||
    $packet_bytes > 65528 || $packet_bytes % 8 != 0} {
    error {Packet capacity must be a multiple of 8 in [24,65528]}
}
set packet_bytes [expr {int($packet_bytes)}]
if {[string trim $output] eq ""} {error "Expected an output directory"}
if {[llength [get_parts -quiet $part]] != 1} {error "Part is not installed: $part"}
set output [file normalize $output]
file mkdir $output
set sources [file join [file dirname [file normalize [info script]]] market_data.tcl]
set_param general.maxThreads 1
puts "Vivado [version -short], part=$part, period_ns=$period, packet_bytes=$packet_bytes"
set failures {}
foreach top {nexus_mold_ingress_with_completion nexus_streaming_mold_ingress} {
    if {[catch {ingress_ooc $sources $top $part $period $packet_bytes [file join $output $top]} message]} {
        lappend failures "$top: $message"
        puts stderr "$top: $message"
    }
    if {[llength [get_projects -quiet]]} {close_project}
}
if {[llength $failures]} {error [join $failures "\n"]}
