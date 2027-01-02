# Post-SSA / post-RA optimization pass source files — build configuration
# Included by the top-level Makefile.  Machine-shape fusions, branch cleanups,
# and post-allocation body-collapse passes operating after SSA phi resolution.

LATE_OPT_INC = -I$(TOP)/source/opt/late -I$(TOP)/source/opt/late/include \
	-I$(TOP)/source/opt/late/scalar \
	-I$(TOP)/source/opt/late/cfg \
	-I$(TOP)/source/opt/late/fusion \
	-I$(TOP)/source/opt/late/memory \
	-I$(TOP)/source/opt/late/dce

LATE_OPT_SRC = \
	source/opt/late/cfg/abort_tail_merge.c \
	source/opt/late/cfg/bool_diamond_branch.c \
	source/opt/late/cfg/if_convert.c \
	source/opt/late/cfg/jump_thread.c \
	source/opt/late/cfg/jumpif_invert.c \
	source/opt/late/cfg/range_test.c \
	source/opt/late/cfg/twin_arms.c \
	source/opt/late/cfg/returnvalue_merge.c \
	source/opt/late/cfg/switch_to_data.c \
	source/opt/late/dce/body_essential.c \
	source/opt/late/dce/compact_nops.c \
	source/opt/late/dce/const_return_uninit_elide.c \
	source/opt/late/dce/dce.c \
	source/opt/late/dce/noreturn_call_epilogue.c \
	source/opt/late/dce/noreturn_collapse.c \
	source/opt/late/dce/null_store_dom_return.c \
	source/opt/late/dce/orphan_cmp_elim.c \
	source/opt/late/dce/redundant_cmp.c \
	source/opt/late/dce/trap_only_body_suppress.c \
	source/opt/late/dce/ub_only_body_elide.c \
	source/opt/late/fusion/add_deref_fold.c \
	source/opt/late/fusion/and64_narrow.c \
	source/opt/late/fusion/assign_fuse.c \
	source/opt/late/fusion/barrel_shift.c \
	source/opt/late/fusion/call_chain_rename.c \
	source/opt/late/fusion/cmp_hi_only.c \
	source/opt/late/fusion/cmp_imm_swap.c \
	source/opt/late/fusion/cmp_narrow_64.c \
	source/opt/late/fusion/disp.c \
	source/opt/late/fusion/gens_fusion.c \
	source/opt/late/fusion/indexed_chain.c \
	source/opt/late/fusion/lea_fold.c \
	source/opt/late/fusion/lea_rmw_fold.c \
	source/opt/late/fusion/pack64.c \
	source/opt/late/fusion/pack64_tautology.c \
	source/opt/late/fusion/pair_reorder.c \
	source/opt/late/fusion/shift64_dead_half.c \
	source/opt/late/fusion/shift64_extract_ubfx.c \
	source/opt/late/fusion/shift_pair_ubfx.c \
	source/opt/late/fusion/shl32_or_chain.c \
	source/opt/late/fusion/stackoff_addr_cse.c \
	source/opt/late/fusion/zero_half64.c \
	source/opt/late/memory/byte_store_merge.c \
	source/opt/late/memory/deref_operand_cse.c \
	source/opt/late/memory/escape_copy_call.c \
	source/opt/late/memory/global_base_share.c \
	source/opt/late/memory/memmove_to_indexed_stores.c \
	source/opt/late/memory/stack_addr_cse.c \
	source/opt/late/memory/store_inplace_arith.c \
	source/opt/late/memory/struct_arg_split.c \
	source/opt/late/scalar/bitfield.c \
	source/opt/late/scalar/bool.c \
	source/opt/late/scalar/branch.c \
	source/opt/late/scalar/div_const.c \
	source/opt/late/scalar/narrow_store.c \
	source/opt/late/scalar/var_tmp_fwd.c

LATE_OPT_HDRS = \
	source/opt/ipa/func_write_summary.h \
	source/opt/ipa/tu_summary.h \
	source/opt/late/include/opt/late/bool.h \
	source/opt/late/include/opt/late/narrow_store.h \
	source/opt/late/include/opt/late/var_tmp_fwd.h \
	source/opt/late/include/opt/late/indexed_chain.h \
	source/opt/late/include/opt/late/pair_reorder.h \
	source/opt/late/include/opt/late/disp.h \
	source/opt/late/include/opt/late/if_convert.h \
	$(OPT_DSL_HEADERS) \
	$(wildcard source/ir/*.h) \
	source/include/tcc.h source/ir/tccir.h

$(X)source/opt/late/%.o: source/opt/late/%.c $(LATE_OPT_HDRS) $(TCC_CORE_DEPS)
	@mkdir -p $(dir $@)
	$S$(CC) -o $@ -c $< $(addsuffix ,$(DEFINES) $(CFLAGS))
