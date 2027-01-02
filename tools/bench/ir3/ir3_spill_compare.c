// SPDX-License-Identifier: MIT
// Compile twice with compare_ir3_spill.py to exercise Mesa's private analysis.
#include <sys/resource.h>
#include <time.h>
#include "ir3_spill.c"

static struct ir3_block *
new_block(struct ir3 *ir, struct ir3_block *pred)
{
   struct ir3_block *block = ir3_block_create(ir);
   list_addtail(&block->node, &ir->block_list);
   if (pred)
      ir3_block_add_predecessor(block, pred);
   return block;
}

static struct ir3_instruction *
emit_value(struct ir3_block *block, opc_t op, struct ir3_instruction *a,
           struct ir3_instruction *b)
{
   struct ir3_instruction *instr = ir3_instr_create_at_end(block, op, 1, 2);
   __ssa_dst(instr)->wrmask = 1;
   if (a)
      __ssa_src(instr, a, 0);
   if (b)
      __ssa_src(instr, b, 0);
   return instr;
}

static void
write_distance(unsigned value)
{
   if (fwrite(&value, sizeof(value), 1, stdout) != 1)
      abort();
}

int
main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   unsigned count = atoi(argv[1]);
   struct ir3_shader_variant *v = rzalloc(NULL, struct ir3_shader_variant);
   struct ir3 *ir = ir3_create(NULL, v);
   struct ir3_block *entry = new_block(ir, NULL);
   struct ir3_instruction *seed = emit_value(entry, OPC_META_INPUT, NULL, NULL);
   // Cross multiple bitset words and keep nonconsecutive names live at joins.
   struct ir3_instruction *wide[129];
   unsigned width = count == 4 ? 129 : 0;
   for (unsigned i = 0; i < width; i++)
      wide[i] = emit_value(entry, OPC_MOV, seed, NULL);
   struct ir3_block *left = new_block(ir, entry);
   struct ir3_block *right = new_block(ir, entry);
   struct ir3_instruction *a = emit_value(left, OPC_META_PARALLEL_COPY, seed, NULL);
   struct ir3_instruction *b = emit_value(right, OPC_MOV, seed, NULL);
   struct ir3_block *join = new_block(ir, left);
   ir3_block_add_predecessor(join, right);
   struct ir3_instruction *x = emit_value(join, OPC_META_PHI, a, b);
   struct ir3_block *head = new_block(ir, join);
   struct ir3_block *body = new_block(ir, head);
   head->loop_depth = body->loop_depth = 1;
   ir3_block_add_predecessor(head, body);
   struct ir3_instruction *phi = emit_value(head, OPC_META_PHI, x, NULL);
   struct ir3_instruction *step = emit_value(body, OPC_ADD_F, phi, seed);
   __ssa_src(phi, step, 0);
   struct ir3_block *tail = head;
   x = phi;
   for (unsigned i = 0; i < count; i++) {
      tail = new_block(ir, tail);
      for (unsigned j = 0; j < 8; j++)
         x = emit_value(tail, OPC_ADD_F, x, seed);
   }

   for (unsigned i = 0; i < width; i += 2)
      x = emit_value(tail, OPC_ADD_F, x, wide[i]);

   struct ra_spill_ctx *ctx = rzalloc(ir, struct ra_spill_ctx);
   ctx->live = ir3_calc_liveness(ir, ir);
   ctx->blocks = rzalloc_array(ctx, struct ra_spill_block_state, ctx->live->block_count);
   clock_t start = clock();
   compute_next_distance(ctx, ir);
   double ms = 1000.0 * (clock() - start) / CLOCKS_PER_SEC;
   struct rusage usage;
   getrusage(RUSAGE_SELF, &usage);
   fprintf(stderr, "%u blocks, %u defs, %.3f ms CPU, %.2f MiB peak RSS\n",
           ctx->live->block_count, ctx->live->definitions_count, ms,
           usage.ru_maxrss / 1048576.0);

   foreach_block (block, &ir->block_list) {
      struct ra_spill_block_state *s = &ctx->blocks[block->index];
      unsigned name;
      BITSET_FOREACH_SET (name, ctx->live->live_in[block->index], ctx->live->definitions_count) {
#ifdef SPARSE
         int idx = find_sorted_u32(s->live_in_defs, s->live_in_count, name);
         if (idx < 0)
            abort();
#else
         unsigned idx = name;
#endif
         write_distance(s->next_use_start[idx]);
      }
      BITSET_FOREACH_SET (name, ctx->live->live_out[block->index], ctx->live->definitions_count) {
#ifdef SPARSE
         int idx = find_sorted_u32(s->live_out_defs, s->live_out_count, name);
         if (idx < 0)
            abort();
#else
         unsigned idx = name;
#endif
         write_distance(s->next_use_end[idx]);
      }
      foreach_instr (instr, &block->instr_list) {
         ra_foreach_src (src, instr)
            write_distance(src->next_use);
         ra_foreach_dst (dst, instr)
            write_distance(dst->next_use);
      }
   }
   ralloc_free(v);
   return 0;
}
