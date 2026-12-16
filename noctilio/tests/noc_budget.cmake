# ── noctilio — the ONE authoritative RAM budget (owner decision) ─────────
#
# 256 KiB of free shared SRAM on the device profile. Every footprint gate
# reads this file; nothing else may restate the number. It is included by
#   - tests/CMakeLists.txt        (generates noc_budget.h for the C tests)
#   - tests/test_size_budget.cmake (the combined static + buffers gate)
#
# WHY THE SUM, NOT THE HALVES (worklist P0.5, owner decision):
# the two footprint gates used to measure complementary halves of the same
# SRAM and each passed against its own 190 KiB notion of the budget:
#   - test_size_budget        static RAM  (data + bss of the device objects)
#   - test_spectro_footprint  configured buffers (seven parts, DEV preset)
# Neither tested their SUM, and the sum was over 190 KiB all along
# (~246 KiB). The budget is now 256 KiB and the combined assertion in
# test_size_budget.cmake is the real gate. Measured split (arm-gcc 15.2.1,
# cortex-m55 -Os, MVE backend, DEV preset):
#   static RAM (data + bss)   66,612 B   of which g_noc is 57,752 B
#   configured buffers       185,656 B   (seven parts, DEV preset)
#   ---------------------------------------------------------------
#   peak RAM demand          252,268 B   headroom 9,876 B
#
# (Re-measured after worklist P1.2 deleted the voice subsystem: static RAM
#  59,028 B, headroom 17,460 B. The figures above are the pre-P1.2 split,
#  kept because the paragraph below refers to them.)
#
# WHAT IS *NOT* IN THIS NUMBER: .text (23,377 B on the same profile). Text
# is flash-resident on the device, so charging it against SRAM would fail a
# configuration that fits. The gates print it alongside so nobody has to
# guess: text + data + bss + buffers = 275,645 B, and that is a flash
# question, not an SRAM one.
#
# The number to attack when this budget tightens again: g_noc alone is
# 57.7 KB of .bss. It is per-track state (track structs, resamples, codec
# handles, spectrum ring). It has never contained voice fields; the
# separate unwired voice singleton `g_voice` (7,584 B) was deleted with the
# subsystem in worklist P1.2, which is why the static half of this budget
# dropped by that amount.

set(NOC_RAM_BUDGET_BYTES 262144) # 256 KiB = 262,144 B

# One-line, diffable summary. Every footprint gate prints exactly one of
# these so `git diff` between two commits shows which half grew.
# Usage: noc_budget_summary(<gate> <charged_static> <buffers> [counted_spill])
# `charged_static` already includes the counted spill bytes (exactly once);
# the optional fourth argument names that derived input in the one-line
# summary so a diff shows when the rings move out of .bss. It is informational:
# adding it again here would double-charge the sum.
function(noc_budget_summary gate static_ram buffers)
    set(_counted_spill 0)
    if(ARGC GREATER 3)
        set(_counted_spill "${ARGV3}")
    endif()
    math(EXPR _sum "${static_ram} + ${buffers}")
    math(EXPR _headroom "${NOC_RAM_BUDGET_BYTES} - ${_sum}")
    set(_status "OK")
    if(_headroom LESS 0)
        set(_status "OVER")
    endif()
    message(STATUS
        "NOCTILIO_RAM_GATE ${gate} static_ram=${static_ram} buffers=${buffers} "
        "counted_spill=${_counted_spill} "
        "sum_ram=${_sum} budget=${NOC_RAM_BUDGET_BYTES} headroom=${_headroom} "
        "status=${_status}")
endfunction()
