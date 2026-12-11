// SPDX-License-Identifier: GPL-2.0
//
// A Mali CSF command stream (arch 10, the G610) built with Mesa's
// cs_builder.h the way Panfrost's pan_csf.c builds one, printed one 64-bit
// instruction per line. Built with GCC on Linux and with clang-cl on
// Windows, the two outputs must be identical (see gen.py). Three
// encodings are also checked against the words Mesa's own cs_builder test
// expects (src/panfrost/genxml/test/cs_builder.cpp), which no compiler
// produced.
#define PAN_ARCH 10
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "genxml/gen_macros.h"
#include "genxml/cs_builder.h"

#define WORDS 2048
static uint64_t out[WORDS];

static void
emit(struct cs_builder *b)
{
   struct cs_index addr = cs_reg64(b, 40), val32 = cs_reg32(b, 42), val64 = cs_reg64(b, 44);
   struct cs_index scratch = cs_reg32(b, 50), flush_id = cs_reg32(b, 74);

   cs_move32_to(b, cs_reg32(b, 42), 0xdeadbeef);
   cs_move48_to(b, addr, 0x0000123456789abcull);
   cs_move64_to(b, val64, 0xfedcba9876543210ull);
   cs_add_imm32(b, val32, val32, -7);
   cs_add_imm64(b, val64, val64, 0x10000);
   cs_umin32(b, val32, val32, scratch);
   cs_load_to(b, cs_reg_tuple(b, 0, 4), addr, BITFIELD_MASK(4), 16);
   cs_load64_to(b, val64, addr, -8);
   cs_store(b, cs_reg_tuple(b, 0, 4), addr, BITFIELD_MASK(4), 32);
   cs_store32(b, val32, addr, 4);
   cs_flush_stores(b);
   cs_wait_slots(b, BITFIELD_MASK(8));
   cs_select_endpoint_sb(b, 2);
   cs_set_scoreboard_entry(b, 3, 0);
   cs_req_res(b, CS_COMPUTE_RES | CS_TILER_RES | CS_IDVS_RES | CS_FRAG_RES);
   cs_run_compute(b, 1, MALI_TASK_AXIS_Z, cs_shader_res_sel(0, 0, 0, 0));
   cs_run_idvs(b, 0x12345678, true, cs_shader_res_sel(1, 1, 1, 1),
               cs_shader_res_sel(2, 2, 2, 2), cs_reg32(b, 60));
   cs_run_idvs(b, 0, false, cs_shader_res_sel(0, 0, 1, 0), cs_shader_res_sel(0, 2, 2, 0),
               cs_undef());
   cs_finish_tiling(b);
   cs_run_fragment(b, true, MALI_TILE_RENDER_ORDER_Z_ORDER);
   cs_finish_fragment(b, true, cs_reg64(b, 52), cs_reg64(b, 54), cs_defer(BITFIELD_BIT(2), 3));
   cs_heap_set(b, cs_reg64(b, 56));
   cs_heap_operation(b, MALI_CS_HEAP_OPERATION_VERTEX_TILER_COMPLETED, cs_now());
   cs_sync32_add(b, true, MALI_CS_SYNC_SCOPE_CSG, val32, addr, cs_defer(BITFIELD_BIT(3), 4));
   cs_sync64_set(b, false, MALI_CS_SYNC_SCOPE_SYSTEM, val64, addr, cs_now());
   cs_sync64_wait(b, true, MALI_CS_CONDITION_GREATER, val64, addr);
   cs_if(b, MALI_CS_CONDITION_GREATER, val32) {
      cs_move32_to(b, scratch, 1);
   } cs_else(b) {
      cs_move32_to(b, scratch, 2);
   }
   cs_while(b, MALI_CS_CONDITION_NEQUAL, val32) {
      cs_add_imm32(b, val32, val32, -1);
   }
   cs_match(b, val32, scratch) {
      cs_case(b, 1) {
         cs_move32_to(b, scratch, 10);
      }
      cs_case(b, 7) {
         cs_move32_to(b, scratch, 70);
      }
      cs_default(b) {
         cs_move32_to(b, scratch, 0);
      }
   }
   cs_store_state(b, addr, 0, MALI_CS_STATE_ERROR_STATUS, cs_now());
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                   MALI_CS_OTHER_FLUSH_MODE_INVALIDATE, flush_id, cs_defer(0, 0));
   cs_wait_slot(b, 0);
   cs_call(b, addr, val32);
   cs_jump(b, addr, val32);
   cs_end(b);
}

/* Mesa's own expectations (test/cs_builder.cpp: basic, maybe_inner_block). */
static int
known(void)
{
   static uint64_t w[16];
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96, .nr_kernel_registers = 4};
   struct cs_buffer buf = {.cpu = w, .gpu = 0, .capacity = 16};
   struct cs_maybe *maybe;
   int bad = 0;

   cs_builder_init(&b, &conf, buf);
   cs_move32_to(&b, cs_reg32(&b, 42), 0xabad1dea);
   cs_if(&b, MALI_CS_CONDITION_GREATER, cs_reg32(&b, 42)) {
      cs_maybe(&b, &maybe) {
         cs_move32_to(&b, cs_reg32(&b, 42), 0xdeadbeef);
      }
      cs_move32_to(&b, cs_reg32(&b, 42), 0xabcdef01);
   }
   cs_patch_maybe(&b, maybe);
   cs_end(&b);
   static const uint64_t expect[] = {
      0x022a0000abad1dea, /* MOVE32 r42, #0xabad1dea */
      0x16002a0000000002, /* BRANCH le, r42, #0x2 */
      0x022a0000deadbeef, /* MOVE32 r42, #0xdeadbeef */
      0x022a0000abcdef01, /* MOVE32 r42, #0xabcdef01 */
   };
   if (b.root_chunk.size != 4)
      bad = 1;
   for (unsigned i = 0; i < 4; i++)
      if (w[i] != expect[i]) {
         printf("known: word %u is %016" PRIx64 ", Mesa's test expects %016" PRIx64 "\n", i, w[i],
                expect[i]);
         bad = 1;
      }
   cs_builder_fini(&b);
   return bad;
}

int
main(void)
{
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96, .nr_kernel_registers = 4};
   struct cs_buffer buf = {.cpu = out, .gpu = 0x100000000ull, .capacity = WORDS};

   memset(out, 0, sizeof(out));
   cs_builder_init(&b, &conf, buf);
   emit(&b);
   if (!cs_is_valid(&b)) {
      printf("the builder ran out of space\n");
      return 1;
   }
   printf("%u instructions\n", (unsigned)b.root_chunk.size);
   for (unsigned i = 0; i < b.root_chunk.size; i++)
      printf("%4u %016" PRIx64 "\n", i, out[i]);
   cs_builder_fini(&b);

   if (known()) {
      printf("FAIL: encodings differ from Mesa's cs_builder test\n");
      return 1;
   }
   printf("known encodings: as Mesa's cs_builder test expects\n");
   return 0;
}
