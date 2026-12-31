# Pre-SSA optimization pass source files — build configuration
# Included by the top-level Makefile.  Passes that prepare and normalize
# aggregates, stack slots, and early whole-body folds before SSA construction.

PRE_SSA_OPT_INC = -I$(TOP)/source/opt/pre_ssa \
	-I$(TOP)/source/opt/pre_ssa/cfg \
	-I$(TOP)/source/opt/pre_ssa/dce \
	-I$(TOP)/source/opt/pre_ssa/memory \
	-I$(TOP)/source/opt/pre_ssa/scalar

PRE_SSA_OPT_SRC = \
	source/opt/pre_ssa/cfg/switch_head.c \
	source/opt/pre_ssa/dce/infinite_self_recursion.c \
	source/opt/pre_ssa/dce/uninit_ub.c \
	source/opt/pre_ssa/memory/block_copy_init.c \
	source/opt/pre_ssa/memory/mem_init.c \
	source/opt/pre_ssa/memory/param_copy_alias.c \
	source/opt/pre_ssa/memory/param_home_fwd.c \
	source/opt/pre_ssa/memory/ptr_local_fwd.c \
	source/opt/pre_ssa/memory/small_global_memset_to_store.c \
	source/opt/pre_ssa/memory/small_memset_to_store.c \
	source/opt/pre_ssa/memory/sra.c \
	source/opt/pre_ssa/memory/sret_nrvo.c \
	source/opt/pre_ssa/memory/yf_promote.c \
	source/opt/pre_ssa/scalar/const_call_fold.c \
	source/opt/pre_ssa/scalar/const_string_calls.c \
	source/opt/pre_ssa/scalar/const_var_prop.c \
	source/opt/pre_ssa/scalar/stack_addr_fold.c

PRE_SSA_OPT_HDRS = \
	source/opt/ipa/func_write_summary.h \
	source/opt/ipa/tu_summary.h \
	$(OPT_DSL_HEADERS) \
	$(wildcard source/ir/*.h) \
	source/include/tcc.h source/ir/tccir.h

$(X)source/opt/pre_ssa/%.o: source/opt/pre_ssa/%.c $(PRE_SSA_OPT_HDRS) $(TCC_CORE_DEPS)
	@mkdir -p $(dir $@)
	$S$(CC) -o $@ -c $< $(addsuffix ,$(DEFINES) $(CFLAGS))
