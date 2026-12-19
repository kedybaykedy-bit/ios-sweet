#!/usr/bin/env python3
"""Adapt pinned HakiOS AIR/Gallium sources to Sweet; never touch a device.

The input is a disposable export of inputs.json's donor revision. Every edit
checks its source context so a changed donor cannot silently make another ABI.
"""
from pathlib import Path
import argparse
import re
import shutil

ROOT=Path(__file__).resolve().parents[1]
NATIVE=ROOT/'userspace/native-metal'

def replace(s,old,new,count=1):
    actual=s.count(old)
    if actual!=count:raise RuntimeError(f'expected {count} matches, found {actual}: {old[:110]!r}')
    return s.replace(old,new)

def adapt_backend(donor):
    air=donor/'tools/mesa/air'
    p=air/'nir_air.h';s=p.read_text()
    s=replace(s,'   unsigned argbuf_id;\n};',
                '   unsigned argbuf_id;\n   unsigned native_read_bytes; /* proved constant-offset UBO extent, zero = unknown */\n};')
    s=replace(s,'   uint64_t bits;      /* its value, as the bits of its type */',
                '   uint64_t bits;      /* little-endian packed scalar/small-vector value */\n   const char *name;    /* declared Metal function-constant name */')
    p.write_text(s)
    p=air/'air_metallib.c';s=p.read_text()
    s=replace(s,'   if (total > size || funcs + 4 > size || bc_off + bc_len > size) {',
                '   if (total > size || funcs > size || size - funcs < 4 || bc_off > size || bc_len > size - bc_off) {')
    s=replace(s,'   p += 4;\n   lib->functions =','''   p += 4;
   if (count > (size - funcs - 4) / 4) {
      *error = "function count exceeds container extent";return false;
   }
   lib->functions =''')
    s=replace(s,'      if (p + 4 > b + size) {','      if ((size_t)(b + size - p) < 4) {')
    s=replace(s,'      const uint8_t *q = p + 4, *end = p + len;\n      if (len < 4 || end > b + size) {',
                '      if (len < 4 || len > (size_t)(b + size - p)) {')
    s=replace(s,'      struct air_metallib_function *f = &lib->functions[lib->num_functions++];',
                '      const uint8_t *q = p + 4, *end = p + len;\n      struct air_metallib_function *f = &lib->functions[lib->num_functions++];')
    s=replace(s,'      while (q + 6 <= end && memcmp(q, "ENDT", 4) != 0) {',
                '      while ((size_t)(end - q) >= 6 && memcmp(q, "ENDT", 4) != 0) {')
    s=replace(s,'         if (v + vlen > end) {','         if (vlen > (size_t)(end - v)) {')
    s=replace(s,'      if (module_off + module_size > bc_len) {',
                '      if (module_off > bc_len || module_size > bc_len - module_off) {')
    p.write_text(s)
    p=air/'air_private.h';s=p.read_text()
    s=replace(s,'   AIR_VAL_PTR_SELECT,','''   AIR_VAL_PTR_SELECT,
   /* A translation-time pointer cell (air_pointer_cells.inc): .elems[0] is the
    * one stored resolution, or .cell_src a constant global's pointer
    * initializer, resolved where it is read. Never bytes in memory.
    */
   AIR_VAL_PTR_CELL,''')
    s=replace(s,'   unsigned num_elems;\n   struct air_val **elems;\n};',
                '   unsigned num_elems;\n   struct air_val **elems;\n   const struct air_value *cell_src;\n};')
    s=replace(s,'   const struct air_function *fn;\n','''   const struct air_function *fn;
   /* translating the static initializers -- and what they call, which is
    * cached and may be reused by the body: no shadow answers then */
   bool in_static_init;
   /* the static initializers were evaluated at translation time (air_pointer_cells.inc) */
   bool static_init_folded;
   /* the executable edges of the function translate_body is in */
   struct air_edges *edges;
''')
    s=replace(s,'      bool skip;            /* llvm.* lists, and anything that failed */\n   } *global_plan;','''      bool skip;            /* llvm.* lists, and anything that failed */
      /* air_pointer_cells.inc */
      bool cell;            /* a constant wrapping one pointer: .cell_leaf */
      const struct air_value *cell_leaf;
      /* program-scope bytes known at translation time: plan_static_constants */
      uint8_t *shadow, *shadow_known;
      uint64_t shadow_size;
   } *global_plan;''')
    p.write_text(s)
    shutil.copy2(NATIVE/'backend/air_pointer_cells.inc',air/'air_pointer_cells.inc')
    shutil.copy2(NATIVE/'tests/air_specialization_check.c',air/'air_specialization_check.c')
    p=air/'meson.build';s=p.read_text()
    s=replace(s,"air2nir = executable(","""# Sweet: generic QuartzCore functions against Apple's own specializations
# (userspace/native-metal/tests/air_specialization_check.c). Host-only.
air_specialization_check = executable(
  'air_specialization_check',
  files('air_specialization_check.c'),
  dependencies : [dep_m, idep_air],
  include_directories : [inc_include, inc_src],
  build_by_default : false,
  install : false,
)

air2nir = executable(""")
    p.write_text(s)
    p=air/'air_to_nir.c';s=p.read_text()
    # iOS 26 (metalfe-32023) writes an inline sampler's state as a [2 x i64] data constant: word 0 is the
    # state word iOS 16 wrote as a single i64, word 1 is new (zero in every QuartzCore 23G90 sampler). 26b5f:
    # "an inline sampler whose state is not a constant" -> "Metal failed to build render pipeline".
    s=replace(s,'''         uint64_t word = 0;
         if (g->init && !air_const_uint(g->init, &word)) {
            air_error(c, "interface: an inline sampler whose state is not a constant");
            return;
         }''','''         uint64_t word = 0;
         if (g->init && !air_const_uint(g->init, &word)) {
            const struct air_constant *k = g->init->kind == AIR_VALUE_CONSTANT ?
               (const struct air_constant *)g->init : NULL;
            uint64_t extra = 0;
            bool ok = false;
            if (k && k->ckind == AIR_CONST_DATA && k->num_elems >= 1) {
               word = k->data[0];
               extra = k->num_elems > 1 ? k->data[1] : 0;
               ok = true;
            } else if (k && k->ckind == AIR_CONST_AGGREGATE && k->num_elems >= 1 &&
                       air_const_uint(k->elems[0], &word)) {
               if (k->num_elems > 1)
                  (void)air_const_uint(k->elems[1], &extra);
               ok = true;
            }
            if (!ok) {
               air_error(c, "interface: an inline sampler whose state is not a constant");
               return;
            }
            if (extra) {
               static unsigned told;
               if (told++ < 8)
                  fprintf(stderr, "SweetNativeMetal: inline sampler %s second state word %#llx ignored (iOS 26 layout)\\n",
                          name, (unsigned long long)extra);
            }
         }''')
    # iOS 26 QuartzCore builds arrays of structs with nested insertvalue on a poison base, e.g. in
    # fixed_frag_lph_cph: insertvalue [N x {...}] poison, v, i, j (26b5g: "an aggregate index out of its value",
    # block 30 instruction 12, opcode 19). The poison aggregate's elements were NULL, so the second index found
    # no aggregate. Nested struct/array elements now start as empty aggregates; scalar leaves stay NONE.
    s=replace(s,'''         struct air_val *v = air_val_agg(c, n);
         /* fields stay NONE until insertvalue puts something there */
         return v;''','''         struct air_val *v = air_val_agg(c, n);
         /* fields stay NONE until insertvalue puts something there; nested
          * aggregates exist (empty) so a multi-index insertvalue can reach them */
         for (unsigned i = 0; i < n; i++) {
            const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem;
            if (et && (et->kind == AIR_TYPE_STRUCT || et->kind == AIR_TYPE_ARRAY)) {
               struct air_constant u = { .base = { .kind = AIR_VALUE_CONSTANT, .type = et },
                                         .ckind = k->ckind };
               if (!(v->elems[i] = air_constant_val(c, &u)))
                  return NULL;
            }
         }
         return v;''')
    # iOS 26 QuartzCore passes a struct's tail padding to a helper by value: variable_blur_downsample_frag_lpf/_lph
    # and the clamp variants call variable_blur_downsample_base(..., [8 x i8] undef, ...) (26b5h: "an array where a
    # number belongs, which has no single NIR width (block 0, instruction 0, opcode 7) (block 0, instruction 0,
    # opcode 17)" -> "Metal failed to build render pipeline"; the refusal was raised while declaring the callee's
    # parameters and pinned on its first instruction). UberShader<...>::set_lum_clip_on_format (f0004/f0005) also
    # takes [2 x FragmentShaderConfig::Image] and [3 x i8] WITH values. An array/struct argument takes no NIR
    # parameter of its own: one that carries nothing binds the caller's empty aggregate (as pointer arguments
    # already do); one with values is flattened, one NIR parameter per SSA leaf, and rebuilt in the callee.
    # Either specialises the callee to its call site (the leaf shape comes from the caller's value).
    s=replace(s,'''      is_param[i] = !ptr;
      specialised |= ptr;
   }''','''      const struct air_type *at = f->args[i].type;
      if (!ptr && at && (at->kind == AIR_TYPE_ARRAY || at->kind == AIR_TYPE_STRUCT)) {
         if (!argv || !argv[i] ||
             (argv[i]->kind != AIR_VAL_AGG && !val_carries_nothing(argv[i]))) {
            air_error(c, "intrinsic: a call passing %s by value as argument %u that is not "
                         "an aggregate here",
                      at->kind == AIR_TYPE_ARRAY ? "an array" : "a struct", i);
            return NULL;
         }
         is_param[i] = false;
         specialised = true;
         continue;
      }
      is_param[i] = !ptr;
      specialised |= ptr;
   }''')
    s=replace(s,'''/* A function of the module, translated as a nir_function so that''','''/* Sweet: an aggregate with no value anywhere in it (undef/poison padding). */
static bool
val_carries_nothing(const struct air_val *v)
{
   if (!v || v->kind == AIR_VAL_NONE)
      return true;
   if (v->kind != AIR_VAL_AGG)
      return false;
   for (unsigned i = 0; i < v->num_elems; i++)
      if (!val_carries_nothing(v->elems[i]))
         return false;
   return true;
}

/* Sweet: an array/struct argument passed with values, one NIR parameter per
 * SSA leaf (translate_callee decided it is no parameter of its own). */
static bool
arg_is_flat(const struct air_function *f, struct air_val **argv, const bool *is_param,
            unsigned i)
{
   const struct air_type *at = f->args[i].type;
   return argv && argv[i] && !is_param[i] && at &&
          (at->kind == AIR_TYPE_ARRAY || at->kind == AIR_TYPE_STRUCT) &&
          argv[i]->kind == AIR_VAL_AGG && !val_holds_ptr(argv[i]) &&
          !val_carries_nothing(argv[i]);
}

static unsigned
val_count_leaves(const struct air_val *v)
{
   if (!v)
      return 0;
   if (v->kind == AIR_VAL_SSA)
      return 1;
   if (v->kind != AIR_VAL_AGG)
      return 0;
   unsigned n = 0;
   for (unsigned i = 0; i < v->num_elems; i++)
      n += val_count_leaves(v->elems[i]);
   return n;
}

static void
declare_leaves(nir_function *fn, unsigned *idx, const struct air_val *v)
{
   if (!v)
      return;
   if (v->kind == AIR_VAL_SSA) {
      fn->params[(*idx)++] = (nir_parameter){
         .num_components = (uint8_t)v->def->num_components,
         .bit_size = (uint8_t)v->def->bit_size,
      };
      return;
   }
   if (v->kind != AIR_VAL_AGG)
      return;
   for (unsigned i = 0; i < v->num_elems; i++)
      declare_leaves(fn, idx, v->elems[i]);
}

static struct air_val *
load_leaves(struct air_ctx *c, struct air_val *v, unsigned *pidx)
{
   if (!v)
      return NULL;
   if (v->kind == AIR_VAL_SSA)
      return air_val_ssa(c, nir_load_param(&c->b, (*pidx)++));
   if (v->kind != AIR_VAL_AGG)
      return v;   /* NONE: no def of the caller in it */
   struct air_val *r = air_val_agg(c, v->num_elems);
   for (unsigned i = 0; i < v->num_elems; i++)
      r->elems[i] = load_leaves(c, v->elems[i], pidx);
   return r;
}

static void
pass_leaves(nir_call_instr *call, unsigned *idx, const struct air_val *v)
{
   if (!v)
      return;
   if (v->kind == AIR_VAL_SSA) {
      call->params[(*idx)++] = nir_src_for_ssa(v->def);
      return;
   }
   if (v->kind != AIR_VAL_AGG)
      return;
   for (unsigned i = 0; i < v->num_elems; i++)
      pass_leaves(call, idx, v->elems[i]);
}

/* A function of the module, translated as a nir_function so that''')
    s=replace(s,'   unsigned nparams = f->num_args + nret;\n','''   unsigned nparams = f->num_args + nret;
   for (unsigned i = 0; i < f->num_args; i++)
      if (arg_is_flat(f, argv, is_param, i))
         nparams += val_count_leaves(argv[i]);
''')
    s=replace(s,'''      if (!is_param[i])
         continue;
      const struct air_type *at = f->args[i].type;
      fn->params[idx++] = (nir_parameter){''','''      if (!is_param[i]) {
         if (arg_is_flat(f, argv, is_param, i))
            declare_leaves(fn, &idx, argv[i]);
         continue;
      }
      const struct air_type *at = f->args[i].type;
      fn->params[idx++] = (nir_parameter){''')
    s=replace(s,'''      if (!is_param[i])
         continue;
      nir_def *a = air_get_ssa(c, in->operands[i + 1]);''','''      if (!is_param[i]) {
         if (arg_is_flat(f, argv, is_param, i))
            pass_leaves(call, &idx, argv[i]);
         continue;
      }
      nir_def *a = air_get_ssa(c, in->operands[i + 1]);''')
    s=replace(s,'               (*out)[num++].index = idx;',
        '               const char *constant_name = md_str(node, 2);\n               (*out)[num].name = constant_name ? ralloc_strdup(mem_ctx, constant_name) : NULL;\n               (*out)[num++].index = idx;')
    s=replace(s,'   return v && (v->kind == AIR_VAL_PTR || v->kind == AIR_VAL_PTR_SELECT);',
                '   return v && (v->kind == AIR_VAL_PTR || v->kind == AIR_VAL_PTR_SELECT ||\n                v->kind == AIR_VAL_PTR_CELL);')
    s=replace(s,'/* -- instructions -','#include "air_pointer_cells.inc"\n\n/* -- instructions -')
    s=replace(s,'   if (base->kind == AIR_VAL_PTR_SELECT) {\n      struct air_val *a = NULL, *b = NULL;','''   if (base->kind == AIR_VAL_PTR_CELL) {
      if (!gep_indices_zero(in))
         return air_error(c, "instruction: getelementptr at an offset into a pointer cell");
      *out = base;
      return true;
   }
   if (base->kind == AIR_VAL_PTR_SELECT) {
      struct air_val *a = NULL, *b = NULL;''')
    s=replace(s,'   if (in->sub == AIR_CAST_BITCAST && dt->kind == AIR_TYPE_POINTER) {\n      struct air_val *v = air_get(c, in->operands[0]);','''   if ((in->sub == AIR_CAST_BITCAST || in->sub == AIR_CAST_ADDRSPACECAST) &&
       dt->kind == AIR_TYPE_POINTER) {
      struct air_val *v = air_get(c, in->operands[0]);
      if (v && (v->kind == AIR_VAL_PTR_CELL ||
                (v->kind == AIR_VAL_PTR_SELECT && in->sub == AIR_CAST_BITCAST))) {
         struct air_val *r = retype_pointer(c, v, dt->elem);
         if (!r)
            return air_error(c, "instruction: a bitcast of a choice with a side that is "
                                "not a pointer");
         air_set(c, &in->base, r);
         return true;
      }
   }
   if (in->sub == AIR_CAST_BITCAST && dt->kind == AIR_TYPE_POINTER) {
      struct air_val *v = air_get(c, in->operands[0]);''')
    s=replace(s,'         /* A choice between two members of an argument buffer cannot be kept','''         /* A condition known at translation time -- function constants, read
          * through the static initializer -- is no choice: take that side.
          */
         nir_def *known_cond = air_get_ssa(c, in->operands[0]);
         uint64_t take;
         if (!known_cond)
            return false;
         if (fold_scalar(c, known_cond, &take)) {
            air_set(c, &in->base, take ? pa : pb);
            return true;
         }
         /* A choice between two members of an argument buffer cannot be kept''')
    s=replace(s,'      /* A local holding a POINTER. Scratch memory cannot hold one',
        '      if (pointer_cell_alloca(c, in)) {\n         air_set(c, &in->base, air_val_cell(c, in->aux_type, NULL));\n         return true;\n      }\n      /* A local holding a POINTER. Scratch memory cannot hold one')
    s=replace(s,'   case AIR_OP_LOAD: {\n      struct air_val *p = air_get(c, in->operands[0]);\n      if (!p)\n         return false;\n','''   case AIR_OP_LOAD: {
      struct air_val *p = air_get(c, in->operands[0]);
      if (!p)
         return false;
      struct air_val *known = p->kind == AIR_VAL_PTR ? shadow_load(c, in, p->ptr) : NULL;
      if (known) {
         air_set(c, &in->base, known);
         return true;
      }
      if (p->kind == AIR_VAL_PTR_CELL ||
          (p->kind == AIR_VAL_PTR_SELECT && in->base.type->kind == AIR_TYPE_POINTER)) {
         if (in->base.type->kind != AIR_TYPE_POINTER)
            return air_error(c, "instruction: a number loaded from a pointer cell");
         struct air_val *v = load_pointer(c, p, in->base.type);
         if (!v)
            return false;
         air_set(c, &in->base, v);
         return true;
      }
''')
    s=replace(s,'      if (val_is_pointerish(sv))\n         return air_error(c, "instruction: a store of a pointer into memory, which this "','''      if (p->kind == AIR_VAL_PTR_CELL) {
         if (p->cell_src)
            return air_error(c, "instruction: a store into a constant pointer");
         if (p->elems[0])
            return air_error(c, "instruction: a second store into a pointer cell");
         if (sv->kind == AIR_VAL_PTR_CELL || !val_is_pointerish(sv))
            return air_error(c, "instruction: a pointer cell stored with something that is "
                                "not a resolution");
         p->elems[0] = sv;
         return true;
      }
      if (val_is_pointerish(sv))
         return air_error(c, "instruction: a store of a pointer into memory, which this "''')
    s=replace(s,'      return air_store_ptr(c, p->ptr, v, in->align);',
                '      shadow_store(c, in, p->ptr, v);\n      return air_store_ptr(c, p->ptr, v, in->align);')
    s=replace(s,'      } else if (g->addrspace == 3) {\n         /* a static threadgroup array */',
                '      } else if (g->is_const && g->init && plan_constant_global(c, pl, g)) {\n         /* air_pointer_cells.inc: constant data, or a pointer cell */\n      } else if (g->addrspace == 3) {\n         /* a static threadgroup array */')
    s=replace(s,'         c->scratch_size += air_type_alloc_size(c->m, g->value_type);\n      }\n   }\n}\n',
                '         c->scratch_size += air_type_alloc_size(c->m, g->value_type);\n      }\n   }\n   if (!c->error[0])\n      plan_static_constants(c);\n}\n')
    s=replace(s,'      if (pl->skip)\n         continue;\n      const struct air_global *g = c->m->globals[i];\n      struct air_ptr p = {','''      if (pl->skip)
         continue;
      const struct air_global *g = c->m->globals[i];
      if (pl->cell) {
         air_set(c, &g->base, air_val_cell(c, g->value_type, pl->cell_leaf));
         continue;
      }
      struct air_ptr p = {''')
    s=replace(s,'      if (!v)\n         return air_error(c, "interface: function constant %u has no value", ptr.binding), NULL;\n','''      if (!v) {
         /* Not supplied: what is read is the global's own initializer, which
          * for a Metal function constant is `undef` -- the uber shaders load
          * all 58 in their static initializer and guard each optional one
          * with is_function_constant_defined. Any other initializer is
          * refused rather than guessed.
          */
         bool declared_undef = false;
         for (unsigned g = 0; c->global_plan && g < c->m->num_globals; g++) {
            const struct air_global_plan *pl = &c->global_plan[g];
            const struct air_constant *k = air_value_as_constant(c->m->globals[g]->init);
            if (!pl->skip && pl->class == AIR_PTR_FUNCTION_CONSTANT &&
                pl->binding == ptr.binding)
               declared_undef = k && (k->ckind == AIR_CONST_UNDEF ||
                                      k->ckind == AIR_CONST_POISON);
         }
         if (!declared_undef)
            return air_error(c, "interface: function constant %u has no value", ptr.binding), NULL;
         res = nir_undef(&c->b, comps, bits);
         break;
      }
''')
    s=replace(s,'resolve_pointer_phi(struct air_ctx *c, const struct air_inst *in, const bool *reachable)',
                'resolve_pointer_phi(struct air_ctx *c, const struct air_inst *in,\n                    const struct air_edges *edges)')
    s=replace(s,'      if (!in->targets[k] || !reachable[in->targets[k]->index])\n         continue;',
                '      if (!in->targets[k] ||\n          !edge_possible(edges, in->targets[k]->index, in->parent->index))\n         continue;')
    s=replace(s,'   for (unsigned oi = 0; oi < num_order; oi++)\n      reachable[order[oi]] = true;\n',
                '   for (unsigned oi = 0; oi < num_order; oi++)\n      reachable[order[oi]] = true;\n   struct air_edges edges;\n   edges_init(c, &edges, f, reachable);\n   struct air_edges *outer_edges = c->edges;\n   c->edges = &edges;\n')
    s=replace(s,'      unsigned bi = order[oi];\n      const struct air_block *blk = &f->blocks[bi];\n      nir_block *nb = nir_block_of(c, blk);','''      unsigned bi = order[oi];
      const struct air_block *blk = &f->blocks[bi];
      if (!block_executable(&edges, bi)) {
         /* dead under the function constants: no instruction, no edge out */
         edges.processed[bi] = true;
         continue;
      }
      nir_block *nb = nir_block_of(c, blk);''')
    s=replace(s,'            if (!resolve_pointer_phi(c, in, reachable))','            if (!resolve_pointer_phi(c, in, &edges))')
    s=replace(s,'         struct hash_entry *e = _mesa_hash_table_search(c->phi_regs, in);\n         air_set(c, &in->base,\n','''         const struct air_value *only = single_incoming(&edges, in);
         if (only) {
            struct air_val *ov = air_get(c, only);
            if (!ov)
               return false;
            air_set(c, &in->base, ov);
            continue;
         }
         struct hash_entry *e = _mesa_hash_table_search(c->phi_regs, in);
         air_set(c, &in->base,
''')
    s=replace(s,'''         if (term->num_targets == 1) {
            nir_goto(&c->b, nir_block_of(c, term->targets[0]));
         } else {
            nir_def *cond = air_get_ssa(c, term->operands[0]);
            if (!cond)
               return false;
            if (term->targets[0] == term->targets[1])
               nir_goto(&c->b, nir_block_of(c, term->targets[0]));
            else
               nir_goto_if(&c->b, nir_block_of(c, term->targets[0]), cond,
                           nir_block_of(c, term->targets[1]));
         }''','''         if (term->num_targets == 1) {
            edge_take(&edges, bi, term->targets[0]);
            nir_goto(&c->b, nir_block_of(c, term->targets[0]));
         } else {
            nir_def *cond = air_get_ssa(c, term->operands[0]);
            uint64_t known = 0;
            if (!cond)
               return false;
            if (term->targets[0] == term->targets[1] || fold_scalar(c, cond, &known)) {
               const struct air_block *to = term->targets[0] == term->targets[1] || known
                                               ? term->targets[0] : term->targets[1];
               edge_take(&edges, bi, to);
               nir_goto(&c->b, nir_block_of(c, to));
            } else {
               edge_take(&edges, bi, term->targets[0]);
               edge_take(&edges, bi, term->targets[1]);
               nir_goto_if(&c->b, nir_block_of(c, term->targets[0]), cond,
                           nir_block_of(c, term->targets[1]));
            }
         }''')
    s=replace(s,'         nir_def *cond = air_get_ssa(c, term->operands[0]);\n         if (!cond)\n            return false;\n         nir_block *deflt = nir_block_of(c, term->targets[0]);','''         nir_def *cond = air_get_ssa(c, term->operands[0]);
         if (!cond)
            return false;
         uint64_t known;
         if (fold_scalar(c, cond, &known)) {
            const struct air_block *to = switch_known_target(term, known, cond->bit_size);
            if (to) {
               edge_take(&edges, bi, to);
               nir_goto(&c->b, nir_block_of(c, to));
               break;
            }
         }
         for (unsigned k = 0; k < term->num_targets; k++)
            edge_take(&edges, bi, term->targets[k]);
         nir_block *deflt = nir_block_of(c, term->targets[0]);''')
    s=replace(s,'      default:\n         return air_error(c, "instruction: block %u ends with opcode %u", bi, term->op);\n      }\n   }\n',
                '      default:\n         return air_error(c, "instruction: block %u ends with opcode %u", bi, term->op);\n      }\n      edges_decided(&edges, bi);\n   }\n   c->edges = outer_edges;\n   if (!edges_check(c, &edges))\n      return false;\n')
    s=replace(s,'            if (!ce)\n               continue; /* an edge from a block the entry cannot reach */\n',
                '            if (!ce)\n               continue; /* an edge from a block the entry cannot reach */\n            if (!edge_possible(&edges, in->targets[k]->index, bi))\n               continue; /* an edge the function constants rule out */\n')
    s=replace(s,'      if (!nir_src_is_const(nir_src_for_ssa(i)))\n         return air_error(c, "instruction: insertelement at a run-time index");','''      if (!nir_src_is_const(nir_src_for_ssa(i))) {
         /* each component compared against the index and selected: exact */
         air_set(c, &in->base,
                 air_val_ssa(c, nir_vector_insert(&c->b, v, x, nir_u2u32(&c->b, i))));
         return true;
      }''')
    s=replace(s,'static void\nrun_static_initializers(struct air_ctx *c)\n{\n',
                'static void\nrun_static_initializers(struct air_ctx *c)\n{\n   store_initializers(c);\n'
                '   if (c->static_init_folded) {\n      store_folded_shadows(c);\n      return;\n   }\n')
    s=replace(s,'   nir_cursor saved_consts = c->const_cursor;\n',
                '   nir_cursor saved_consts = c->const_cursor;\n   struct air_edges *saved_edges = c->edges;\n')
    s=replace(s,'   c->const_cursor = saved_consts;\n','   c->const_cursor = saved_consts;\n   c->edges = saved_edges;\n')
    s=replace(s,'   if (!c.error[0])\n      run_static_initializers(&c);\n',
                '   if (!c.error[0]) {\n      c.in_static_init = true;\n      run_static_initializers(&c);\n      c.in_static_init = false;\n   }\n')
    s=replace(s,'   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));\n',
                '   drop_unread_scratch(c.nir);\n   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));\n')
    s=replace(s,'      if (ptr && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset) {',
                '      uint64_t const_offset;\n      if (ptr && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset &&\n          !fold_scalar(c, argv[i]->ptr.offset, &const_offset)) {')
    s=replace(s,'         air_set(c, &f->args[i], argv[i]);   /* the caller\'s own resolution */','''         struct air_val *a = argv[i];
         if (a->kind == AIR_VAL_PTR && a->ptr.offset) {
            /* a constant byte offset is an immediate: rebuilt in this impl */
            struct air_ptr rp = a->ptr;
            uint64_t bytes = 0;
            fold_scalar(c, a->ptr.offset, &bytes);   /* checked by the caller above */
            rp.offset = nir_imm_int(&c->b, bytes);
            a = air_val_ptr(c, rp);
         }
         air_set(c, &f->args[i], a);   /* the caller's own resolution */''')
    # flattened aggregate arguments (see set_lum_clip_on_format above): rebuilt from their parameters
    s=replace(s,'''         struct air_val *a = argv[i];
         if (a->kind == AIR_VAL_PTR && a->ptr.offset) {''','''         if (arg_is_flat(f, argv, is_param, i)) {
            air_set(c, &f->args[i], load_leaves(c, argv[i], &pidx));
            continue;
         }
         struct air_val *a = argv[i];
         if (a->kind == AIR_VAL_PTR && a->ptr.offset) {''')
    s=replace(s,'         add_varying(c, name, slot, air_nir_components(t), node);',
                '         add_varying(c, md_key_str(node, "air.fragment_input"), slot, air_nir_components(t), node);')
    p.write_text(s)
    p=air/'air_intrinsics.c';s=p.read_text()
    # iOS 26 (26b9b, setting a wallpaper): UberShader::apply_color_opcode samples a texture3d colour LUT that its
    # caller phis with air.get_null_texture_3d() under a function constant; the opcode choosing the LUT branch is a
    # runtime value, so the branch is translated with the null handle -> "argument 0 is not a texture" -> backboardd
    # abort. Metal answers zero for a null texture: a sample/read/gather/query of one is zero, a write does nothing.
    s=replace(s,'   struct air_ptr tex;\n   if (!tex_handle(c, in, 1, AIR_PTR_TEXTURE, &tex))\n      return false;\n',
        '   {\n'
        '      struct air_val *tv = air_get(c, in->operands[1]);\n'
        '      if (tv && tv->kind == AIR_VAL_PTR && tv->ptr.class == AIR_PTR_NONE) {\n'
        '         const struct air_type *rt = in->base.type;\n'
        '         if (!rt || rt->kind == AIR_TYPE_VOID)\n'
        '            return true;   /* a write to no texture */\n'
        '         /* { value, residency } (26b9c: sample_texture_3d) or a bare value */\n'
        '         const struct air_type *vt = rt->kind == AIR_TYPE_STRUCT && rt->num_members ? rt->members[0] : rt;\n'
        '         if (vt->kind == AIR_TYPE_STRUCT || vt->kind == AIR_TYPE_ARRAY || vt->kind == AIR_TYPE_POINTER || rt->kind == AIR_TYPE_ARRAY)\n'
        '            return air_error(c, "intrinsic: air.%s of a null texture with an aggregate result", n->part[0]);\n'
        '         set_tex_result(c, in, nir_imm_zero(&c->b, air_nir_components(vt), air_nir_bit_size(c, vt)));\n'
        '         return true;\n'
        '      }\n'
        '   }\n'
        '   struct air_ptr tex;\n   if (!tex_handle(c, in, 1, AIR_PTR_TEXTURE, &tex))\n      return false;\n')
    # iOS 26 (26b9b): the uber shader's other branches call air.fmax3.f16 ("pipeline refused: intrinsic:
    # air.fmax3.f16" -> backboardd abort); fmin3/median3 are the same family. Metal: max/min/median of three.
    s=replace(s,'   } else if (!strcmp(op, "fast_fmin") || !strcmp(op, "fmin") || !strcmp(op, "min")) {\n',
        '   } else if (!strcmp(op, "fast_fmax3") || !strcmp(op, "fmax3") || !strcmp(op, "max3")) {\n'
        '      r = is_float ? nir_fmax(&c->b, nir_fmax(&c->b, a[0], a[1]), a[2])\n'
        '                   : (is_signed ? nir_imax(&c->b, nir_imax(&c->b, a[0], a[1]), a[2])\n'
        '                                : nir_umax(&c->b, nir_umax(&c->b, a[0], a[1]), a[2]));\n'
        '   } else if (!strcmp(op, "fast_fmin3") || !strcmp(op, "fmin3") || !strcmp(op, "min3")) {\n'
        '      r = is_float ? nir_fmin(&c->b, nir_fmin(&c->b, a[0], a[1]), a[2])\n'
        '                   : (is_signed ? nir_imin(&c->b, nir_imin(&c->b, a[0], a[1]), a[2])\n'
        '                                : nir_umin(&c->b, nir_umin(&c->b, a[0], a[1]), a[2]));\n'
        '   } else if (!strcmp(op, "fast_fmedian3") || !strcmp(op, "fmedian3") || !strcmp(op, "median3")) {\n'
        '      /* median(a, b, c) = max(min(a, b), min(max(a, b), c)) */\n'
        '      if (is_float)\n'
        '         r = nir_fmax(&c->b, nir_fmin(&c->b, a[0], a[1]), nir_fmin(&c->b, nir_fmax(&c->b, a[0], a[1]), a[2]));\n'
        '      else if (is_signed)\n'
        '         r = nir_imax(&c->b, nir_imin(&c->b, a[0], a[1]), nir_imin(&c->b, nir_imax(&c->b, a[0], a[1]), a[2]));\n'
        '      else\n'
        '         r = nir_umax(&c->b, nir_umin(&c->b, a[0], a[1]), nir_umin(&c->b, nir_umax(&c->b, a[0], a[1]), a[2]));\n'
        '   } else if (!strcmp(op, "fast_fmin") || !strcmp(op, "fmin") || !strcmp(op, "min")) {\n')
    # iOS 26 (26b6f): texture.read() compiles to air.read_texture_*(tex, air.get_read_sampler(), coord, <int offset>,
    # lod, ...): a placeholder sampler after the texture and an integer offset after the coordinate, neither in the
    # iOS 16 form. compute_average_luma was refused "intrinsic: air.get_read_sampler" -> backboardd abort on app open.
    s=replace(s,'   if (!strcmp(n.part[0], "is_function_constant_defined"))\n      return fc_defined_op(c, in);\n',
        '   if (!strcmp(n.part[0], "is_function_constant_defined"))\n      return fc_defined_op(c, in);\n'
        '   if (!strcmp(n.part[0], "get_read_sampler")) {\n'
        '      /* a read takes no sampler state: a placeholder only read_texture_* skips */\n'
        '      struct air_ptr none = { .class = AIR_PTR_NONE };\n'
        '      air_set(c, &in->base, air_val_ptr(c, none));\n'
        '      return true;\n'
        '   }\n')
    s=replace(s,
        '   if (have_sampler) {\n'
        '      if (!tex_handle(c, in, arg, AIR_PTR_SAMPLER, &samp))\n'
        '         return false;\n'
        '      arg++;\n'
        '   }\n',
        '   if (have_sampler) {\n'
        '      if (!tex_handle(c, in, arg, AIR_PTR_SAMPLER, &samp))\n'
        '         return false;\n'
        '      arg++;\n'
        '   }\n'
        '   /* iOS 26 read: the air.get_read_sampler() placeholder after the texture */\n'
        '   bool read26 = !strcmp(t.op, "read") && in->num_operands > arg && in->operands[arg]->type &&\n'
        '                 in->operands[arg]->type->kind == AIR_TYPE_POINTER;\n'
        '   if (read26)\n'
        '      arg++;\n')
    s=replace(s,
        '   nir_def *coord = tex_coord_and_layer(c, in, &t, n, &arg, ncoord);\n'
        '   if (!coord)\n'
        '      return false;\n'
        '\n'
        '   if (!strcmp(t.op, "read") && tex.is_image) {\n',
        '   nir_def *coord = tex_coord_and_layer(c, in, &t, n, &arg, ncoord);\n'
        '   if (!coord)\n'
        '      return false;\n'
        '   /* and the iOS 26 read: an integer texel offset after the coordinate */\n'
        '   nir_def *read_offset = NULL;\n'
        '   if (read26) {\n'
        '      if (in->num_operands <= arg || !(read_offset = air_get_ssa(c, in->operands[arg++])))\n'
        '         return false;\n'
        '      if (all_zero(read_offset))\n'
        '         read_offset = NULL;\n'
        '   }\n'
        '\n'
        '   if (!strcmp(t.op, "read") && tex.is_image) {\n'
        '      if (read_offset)\n'
        '         return air_error(c, "intrinsic: air.%s of an image with a texel offset", n->part[0]);\n')
    s=replace(s,
        '      op = t.is_ms ? nir_texop_txf_ms : nir_texop_txf;\n'
        '      srcs[nsrc++] = (nir_tex_src){\n'
        '         .src_type = t.is_ms ? nir_tex_src_ms_index : nir_tex_src_lod,\n'
        '         .src = nir_src_for_ssa(which),\n'
        '      };\n',
        '      op = t.is_ms ? nir_texop_txf_ms : nir_texop_txf;\n'
        '      srcs[nsrc++] = (nir_tex_src){\n'
        '         .src_type = t.is_ms ? nir_tex_src_ms_index : nir_tex_src_lod,\n'
        '         .src = nir_src_for_ssa(which),\n'
        '      };\n'
        '      if (read_offset)\n'
        '         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_offset,\n'
        '                                       .src = nir_src_for_ssa(nir_u2u32(&c->b, read_offset)) };\n')
    s=replace(s,'   struct air_tex_name t;\n   if (!parse_tex_name(n->part[0], &t))\n','''   /* metal::texture2d() and its kin: a NULL handle, which is no binding. Every
    * member but is_null_texture is undefined on one, so a use that reaches
    * tex_handle is refused there; the QuartzCore uber shaders only phi it with
    * their texture arguments, on edges their function constants decide.
    */
   if (!strncmp(n->part[0], "get_null_", 9) && in->base.type->kind == AIR_TYPE_POINTER) {
      struct air_ptr p = { .class = AIR_PTR_NONE };
      air_set(c, &in->base, air_val_ptr(c, p));
      return true;
   }
   struct air_tex_name t;
   if (!parse_tex_name(n->part[0], &t))
''')
    p.write_text(s)
    shutil.copy2(NATIVE/'backend/air_live_resources.inc',air/'air_live_resources.inc')
    shutil.copy2(NATIVE/'backend/air_stage_link.inc',air/'air_stage_link.inc')
    shutil.copy2(NATIVE/'backend/air_vertex_exports.inc',air/'air_vertex_exports.inc')
    for name in ('sweet_native_ext.h','sweet_native_ext.c'):shutil.copy2(NATIVE/'backend'/name,air/name)
    p=air/'air_metal.h';s=p.read_text()
    # iOS 26 (26b6g): compute_average_luma's tg_mem is a [[threadgroup(0)]] buffer sized by
    # -setThreadgroupMemoryLength:atIndex:; every dispatch was refused (73x "the dispatch failed ... has no
    # argument for it"). The frontend's copy of this struct gets the same field (adapt_frontend).
    s=replace(s,'\tstruct rwa_sampler *const *samplers;\n\tunsigned sampler_count;\n};',
                '\tstruct rwa_sampler *const *samplers;\n\tunsigned sampler_count;\n'
                '\tunsigned threadgroup_bytes;   /* Sweet: -setThreadgroupMemoryLength:atIndex:0 */\n};')
    p.write_text(s)
    p=air/'air_metal.c';s=p.read_text()
    s=replace(s,'''   if (compute->dynamic_threadgroup) {
      say(why, why_size, "%s takes a threadgroup buffer whose size only the dispatch can "
                         "give (Metal's -setThreadgroupMemoryLength:atIndex:), and this "
                         "call has no argument for it", name);
      return -1;
   }
''','''   if (compute->dynamic_threadgroup && !bindings->threadgroup_bytes) {
      say(why, why_size, "%s takes a threadgroup buffer whose size only the dispatch can "
                         "give (Metal's -setThreadgroupMemoryLength:atIndex:), and none "
                         "was set", name);
      return -1;
   }
''')
    s=replace(s,'''   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
   };
''','''   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
      /* the dispatch-sized threadgroup buffer, after the shader's own (its base is 0
       * when it has none, which is what the translator assumes) */
      .variable_shared_mem = compute->dynamic_threadgroup ? bindings->threadgroup_bytes : 0,
   };
''')
    p.write_text(s)
    p=air/'air_metal.h';s=p.read_text()
    s=replace(s,'\tunsigned fragment_buffer_table_count;\n};', '''\tunsigned fragment_buffer_table_count;
    /* Native ABI extension, shared by frontend and backend in this build. */
    float native_viewport[4];  /* x,y,width,height */
    unsigned native_scissor[4]; /* x,y,width,height */
    float native_blend[4];
    unsigned native_flags; /* bit0 viewport, bit1 scissor, bit2 blend */
    unsigned native_cull, native_winding, native_fill;
};''')
    p.write_text(s)
    # build 16 diagnostic: name each scratch load the shadows cannot answer (air_pointer_cells.inc)
    p2=air/'air_to_nir.c';s2=p2.read_text()
    s2=replace(s2,'''      struct air_val *known = p->kind == AIR_VAL_PTR ? shadow_load(c, in, p->ptr) : NULL;
      if (known) {
         air_set(c, &in->base, known);
         return true;
      }
''','''      struct air_val *known = p->kind == AIR_VAL_PTR ? shadow_load(c, in, p->ptr) : NULL;
      if (known) {
         air_set(c, &in->base, known);
         return true;
      }
      if (p->kind == AIR_VAL_PTR)
         note_unfolded_scratch_load(c, in, p->ptr);
''')
    p2.write_text(s2)
    p=air/'air_metal.c';s=p.read_text()
    # iOS 26 (26b6a): CoreAnimation's waitUntilCompleted reaches finish_or_say_why while a command buffer still
    # runs on the A618 (RBBM_STATUS busy, all commands consumed) for 3-5 s; the 2 s limit marked the device lost
    # and the next compute pipeline failed -> "Metal failed to build compute pipeline". Same 20 s as completion.
    s=replace(s,'#define RWA_FENCE_TIMEOUT_NS 2000000000ull','#define RWA_FENCE_TIMEOUT_NS 20000000000ull')
    s=replace(s,'"the GPU did not finish the %s within two seconds. Anything in "',
                '"the GPU did not finish the %s within twenty seconds. Anything in "')
    s=replace(s,'#include "air_metal.h"','#include "sweet_native_ext.h"\n#include "util/u_framebuffer.h"\n#include <math.h>\n#include <time.h>\n#include "util/u_upload_mgr.h"\nstatic void native_pass_note(const char *, unsigned, unsigned);\nstatic int native_should_skip(const char *);\nstatic unsigned native_compute_count;')
    s=replace(s,'#include "nir_air.h"','#include "nir_air.h"\n#include "air_live_resources.inc"\n#include "air_stage_link.inc"\n#include "air_vertex_exports.inc"')
    # Metal ALWAYS enables primitive restart for indexed strip draws (0xFFFF /
    # 0xFFFFFFFF), the donor turned it off ("Metal has no restart index"). The
    # restart value then counted as vertex 65535 in index_range, the vertex
    # stream bounds check refused the whole draw, and every stroked path
    # CoreAnimation draws as a restart-separated strip vanished (Control Centre
    # glyph outlines, status-bar battery outline, battery widget ring).
    s=replace(s,"""static void
index_range(const uint8_t *indices, unsigned count, unsigned index_size, unsigned *min_out,
            unsigned *max_out)
{
   unsigned min = UINT32_MAX, max = 0;""","""static void
index_range(const uint8_t *indices, unsigned count, unsigned index_size, bool restart,
            unsigned *min_out, unsigned *max_out)
{
   const unsigned restart_index = index_size == 2 ? 0xffffu : 0xffffffffu;
   unsigned min = UINT32_MAX, max = 0;""")
    s=replace(s,"""         memcpy(&u, indices + (size_t)i * 4, sizeof(u));
         v = u;
      }
      if (v < min)""","""         memcpy(&u, indices + (size_t)i * 4, sizeof(u));
         v = u;
      }
      if (restart && v == restart_index)
         continue;
      if (v < min)""")
    s=replace(s,"""   *min_out = min;
   *max_out = max;
}""","""   if (min > max)
      min = max = 0;   /* nothing but restarts: draws nothing */
   *min_out = min;
   *max_out = max;
}""")
    s=replace(s,"""      index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                  draw->index_buffer_offset, draw->vertex_count, index_size, &min_index,
                  &max_index);""","""      index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                  draw->index_buffer_offset, draw->vertex_count, index_size,
                  prim == MESA_PRIM_LINE_STRIP || prim == MESA_PRIM_TRIANGLE_STRIP,
                  &min_index, &max_index);""")
    s=replace(s,"""      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = true,
         .index_size = (uint16_t)index_size,""","""      const bool strip = prim == MESA_PRIM_LINE_STRIP || prim == MESA_PRIM_TRIANGLE_STRIP;
      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = true,
         .index_size = (uint16_t)index_size,
         .primitive_restart = index_size && strip,
         .restart_index = index_size == 2 ? 0xffffu : 0xffffffffu,""")
    # Metal lines are one pixel wide; the donor's rasterizer state left
    # line_width at 0 and freedreno programs GRAS_SU_CNTL.LINEHALFWIDTH from it,
    # so every MTLPrimitiveTypeLine draw rasterised nothing. CoreAnimation
    # draws the edges of vector shapes as lines into coverage masks
    # (com.apple.coreanimation.draw.*Tcma*Lln* pipelines, prim 1 in the draw
    # log): Control Centre glyphs, status-bar battery outline, widget rings.
    s=replace(s,"""      &(struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
""","""      &(struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         .line_width = 1.0f, .point_size = 1.0f,
""")
    # Diagnostics for missing Control Centre vector glyphs (2026-11-02): the
    # first uploads into one-byte textures (CoreAnimation's coverage masks)
    # with their geometry and how many texels are non-zero.
    s=replace(s,'''   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res, level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          row * box.height);
   return 0;
}''','''   if (util_format_get_blocksize(texture->res->format) == 1) {
      static unsigned logged;
      if (logged < 48) {
         unsigned nonzero = 0, maxv = 0;
         for (int y = 0; y < box.height; y++)
            for (int x = 0; x < box.width; x++) {
               unsigned v = ((const uint8_t *)bytes)[(size_t)y * row + x];
               nonzero += v != 0;
               maxv = v > maxv ? v : maxv;
            }
         logged++;
         fprintf(stderr, "SweetNativeMetal: 1-byte upload %s %ux%u level %u region %d,%d %dx%d stride %zu nonzero %u max %u\\n",
                 texture->format_name, texture->res->width0, texture->res->height0, level,
                 box.x, box.y, box.width, box.height, row, nonzero, maxv);
      }
   }
   if (texture->res->format == PIPE_FORMAT_R16G16B16A16_FLOAT) {
      static unsigned logged16;
      if (logged16 < 24) {
         logged16++;
         const uint16_t *h = (const uint16_t *)bytes;
         const unsigned w = box.width, last = w ? w - 1 : 0;
         const unsigned at[4] = { 0, w / 4, w / 2, last };
         char vals[256] = "";
         for (unsigned k = 0; k < 4; k++) {
            const uint16_t *t = h + (size_t)at[k] * 4;
            size_t used = strlen(vals);
            snprintf(vals + used, sizeof(vals) - used, " [%u]=%.3f,%.3f,%.3f,%.3f", at[k],
                     _mesa_half_to_float(t[0]), _mesa_half_to_float(t[1]),
                     _mesa_half_to_float(t[2]), _mesa_half_to_float(t[3]));
         }
         fprintf(stderr, "SweetNativeMetal: f16 upload %ux%u region %d,%d %dx%d stride %zu%s\\n",
                 texture->res->width0, texture->res->height0, box.x, box.y, box.width,
                 box.height, row, vals);
      }
   }
   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res, level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          row * box.height);
   return 0;
}''')
    s=replace(s,'   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);',
                '   native_prune_direct_resources(fs, &render->finfo);\n   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);')
    s=replace(s,'      if (render->vinfo.stage != MESA_SHADER_VERTEX) {',
                '      native_prune_direct_resources(vs, &render->vinfo);\n      if (render->vinfo.stage != MESA_SHADER_VERTEX) {')
    s=replace(s,'   if (compute->info.stage != MESA_SHADER_COMPUTE) {',
                '   native_prune_direct_resources(compute->nir, &compute->info);\n   if (compute->info.stage != MESA_SHADER_COMPUTE) {')
    s=replace(s,'   render->fs_cso = make_stage_cso(device, fs, why, why_size);',
                '   if (!render->generated_vertex && !native_link_stages(vs, &render->vinfo, fs, &render->finfo, why, why_size))\n      goto fail;\n   render->fs_cso = make_stage_cso(device, fs, why, why_size);')
    # Gallium frontends must run the screen's NIR finalizer before creating
    # shader state. ir3's later post-finalizer does not replace this callback.
    s=replace(s,'static void\nfinalize_for_gallium(nir_shader *nir, struct pipe_screen *screen)\n{',
                'static bool\nfinalize_for_gallium(nir_shader *nir, struct pipe_screen *screen, char *why, size_t why_size)\n{')
    s=replace(s,'   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,\n            type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);\n}',
                '   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));\n   if (screen->finalize_nir) {\n      char *error = screen->finalize_nir(screen, nir);\n      if (error) {say(why, why_size, "NIR finalization: %s", error);free(error);return false;}\n   }\n   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,\n            type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);\n   native_widen_vertex_exports(nir);\n   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));\n   return true;\n}')
    s=replace(s,'   finalize_for_gallium(cs, device->screen);',
                '   if (!finalize_for_gallium(cs, device->screen, why, why_size)) {ralloc_free(cs);return NULL;}')
    s=replace(s,'   finalize_for_gallium(clone, device->screen);',
                '   if (!finalize_for_gallium(clone, device->screen, why, why_size)) {ralloc_free(clone);return NULL;}')
    # create_sampler_view gives the frontend a reference. Gallium may retain
    # additional references in its context/state caches; only the final release
    # may invoke sampler_view_destroy.
    s=replace(s,'   if (texture->view)\n      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);',
                '   pipe_sampler_view_reference(&texture->view, NULL);')
    # Texture storage/format is immutable here. Keep its level-zero surface
    # instead of allocating an identical Gallium view for every CA draw.
    s=replace(s,'   struct pipe_sampler_view *view;  /* made when a dispatch first samples it, then kept */',
                '   struct pipe_sampler_view *view;  /* made when a dispatch first samples it, then kept */\n   struct pipe_surface *native_surface;')
    s=replace(s,'   pipe_resource_reference(&texture->res, NULL);\n   free(texture);',
                '   pipe_surface_reference(&texture->native_surface, NULL);\n   pipe_resource_reference(&texture->res, NULL);\n   free(texture);')
    s=replace(s,'rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw,',
                'native_render_draw(struct rwa_render *render, const struct rwa_draw *draw,')
    # Return one transient reference so existing draw cleanup stays balanced.
    s=replace(s,'surf[i] = pipe->create_surface(pipe, draw->color[i]->res,\n         &(struct pipe_surface){ .format = draw->color[i]->res->format });',
                'surf[i] = native_render_surface(draw->color[i]);')
    s=replace(s,'zsurf = pipe->create_surface(pipe, draw->depth->res,\n         &(struct pipe_surface){ .format = draw->depth->res->format });',
                'zsurf = native_render_surface(draw->depth);')
    s=replace(s,'int\nnative_render_draw(', 'static int\nnative_render_draw(')
    at=s.index('static int\nnative_render_draw(')
    s=s[:at]+'''static struct pipe_surface *
native_render_surface(struct rwa_texture *texture)
{
   if (!texture->native_surface)
      texture->native_surface = texture->device->pipe->create_surface(texture->device->pipe,
         texture->res, &(struct pipe_surface){ .format = texture->res->format });
   struct pipe_surface *surface = NULL;
   if (texture->native_surface) pipe_surface_reference(&surface, texture->native_surface);
   return surface;
}

'''+s[at:]
    s=replace(s,'   bool software;','''   bool software;
   bool in_command, lost;
   uint64_t native_begin_ns, native_window_ns, native_draw_ns, native_encode_ns, native_finish_ns;
   uint64_t native_draw_count, native_command_count, native_phase_ns[4];
   uint64_t native_encode_max_ns; unsigned native_draws_max;
   struct pipe_constant_buffer native_cb[PIPE_SHADER_TYPES][PIPE_MAX_CONSTANT_BUFFERS];
   bool native_cb_valid[PIPE_SHADER_TYPES][PIPE_MAX_CONSTANT_BUFFERS], native_buffer_writes;
   uint64_t native_cb_calls, native_cb_reused, native_cb_ns;
   struct pipe_viewport_state native_vp; bool native_vp_valid;
   struct pipe_scissor_state native_sc; bool native_sc_valid;
   struct pipe_blend_color native_bc; bool native_bc_valid;
   void *native_blend, *native_dsa, *native_rast, *native_vs, *native_fs, *native_velem;
   unsigned char native_sref[2]; bool native_sref_valid;
   struct {
      const void *source;
      unsigned bytes;
      uint64_t generation;
      struct pipe_constant_buffer cb;
      unsigned char *copy;
   } native_uploads[256];
   unsigned native_upload_count;
   uint64_t native_upload_generation, native_upload_hits, native_upload_misses, native_upload_ns, native_upload_bytes;
   uint64_t native_uniform_trimmed, native_uniform_trim_bytes;
   struct pipe_sampler_view *native_views[PIPE_SHADER_TYPES][RWA_MAX_TEXTURES];
   struct pipe_image_view native_images[PIPE_SHADER_TYPES][RWA_MAX_TEXTURES];
   void *native_samplers[PIPE_SHADER_TYPES][RWA_MAX_TEXTURES];
   bool native_views_valid[PIPE_SHADER_TYPES], native_images_valid[PIPE_SHADER_TYPES], native_samplers_valid[PIPE_SHADER_TYPES];
   uint64_t native_views_ns, native_images_ns, native_samplers_ns, native_binding_reused;
   unsigned native_pending_views[PIPE_SHADER_TYPES], native_pending_images[PIPE_SHADER_TYPES];
   unsigned native_pending_samplers[PIPE_SHADER_TYPES];
   struct pipe_framebuffer_state batch_fb;
   struct rwa_constant constants[3][256];
   unsigned constant_count[3];''')
    s=replace(s,'/* PRINTFLIKE,', '''static unsigned native_constants(struct rwa_device *, unsigned, void *, const void *,
                                  size_t, struct air_constant_value **);

/* PRINTFLIKE,''')
    # All command work retains its resources until command_end. Avoid clearing
    # sampler/image bindings between adjacent draws; clear the union at the end.
    s=replace(s,'   struct pipe_context *pipe = device->pipe;\n   if (bound->num_views)','''   if (device->in_command) {
      device->native_pending_views[stage]=MAX2(device->native_pending_views[stage],bound->num_views);
      device->native_pending_images[stage]=MAX2(device->native_pending_images[stage],bound->num_images);
      device->native_pending_samplers[stage]=MAX2(device->native_pending_samplers[stage],bound->num_samplers);
      return;
   }
   struct pipe_context *pipe = device->pipe;
   if (bound->num_views)''')
    # Clear stale trailing slots when a new shader uses fewer resources. The
    # remaining bindings are reused, not blindly unbound and rebound per draw.
    s=replace(s,'   if (num_views)\n      pipe->set_sampler_views(pipe, stage, 0, num_views, 0, false, views);','''   unsigned old_views=device->native_pending_views[stage];
   if (device->in_command && device->native_views_valid[stage] &&
       !memcmp(device->native_views[stage],views,sizeof(views)))device->native_binding_reused++;
   else {
      uint64_t began=native_now_ns();
      if (num_views || old_views)
         pipe->set_sampler_views(pipe, stage, 0, num_views,
            old_views>num_views?old_views-num_views:0, false, views);
      device->native_views_ns+=native_now_ns()-began;
      memcpy(device->native_views[stage],views,sizeof(views));device->native_views_valid[stage]=true;
   }''')
    s=replace(s,'   if (num_images)\n      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);','''   unsigned old_images=device->native_pending_images[stage];
   if (device->in_command && device->native_images_valid[stage] &&
       !memcmp(device->native_images[stage],images,sizeof(images)))device->native_binding_reused++;
   else {
      uint64_t began=native_now_ns();
      if (num_images || old_images)
         pipe->set_shader_images(pipe, stage, 0, num_images,
            old_images>num_images?old_images-num_images:0, images);
      device->native_images_ns+=native_now_ns()-began;
      memcpy(device->native_images[stage],images,sizeof(images));device->native_images_valid[stage]=true;
   }''')
    s=replace(s,'   if (num_samplers)\n      pipe->bind_sampler_states(pipe, stage, 0, num_samplers, samplers);','''   unsigned sampler_slots=MAX2(num_samplers,device->native_pending_samplers[stage]);
   if (device->in_command && device->native_samplers_valid[stage] &&
       !memcmp(device->native_samplers[stage],samplers,sizeof(samplers)))device->native_binding_reused++;
   else {
      uint64_t began=native_now_ns();
      if (sampler_slots)pipe->bind_sampler_states(pipe, stage, 0, sampler_slots, samplers);
      device->native_samplers_ns+=native_now_ns()-began;
      memcpy(device->native_samplers[stage],samplers,sizeof(samplers));device->native_samplers_valid[stage]=true;
   }''')
    s=replace(s,'static int\nnative_render_draw(','''static uint64_t native_now_ns(void);
static void native_draw_checkpoint(struct rwa_device *d,uint64_t *at,unsigned phase)
{
   uint64_t now=native_now_ns();d->native_phase_ns[phase]+=now-*at;*at=now;
}
static int
native_render_draw(''')
    s=replace(s,'   const char *fname = render->finfo.entry_point ? render->finfo.entry_point',
                '   uint64_t native_phase_at=native_now_ns();\n   const char *fname = render->finfo.entry_point ? render->finfo.entry_point')
    s=replace(s,'   float znear = draw->depth_range ? draw->depth_range[0] : 0.0f;',
                '   native_draw_checkpoint(device,&native_phase_at,0);\n   float znear = draw->depth_range ? draw->depth_range[0] : 0.0f;')
    s=replace(s,'   struct rwa_bound fbound = { 0 }, vbound = { 0 };',
                '   native_draw_checkpoint(device,&native_phase_at,1);\n   struct rwa_bound fbound = { 0 }, vbound = { 0 };')
    s=replace(s,'   /* clear_color NULL is MTLLoadActionLoad:',
                '   native_draw_checkpoint(device,&native_phase_at,2);\n   /* clear_color NULL is MTLLoadActionLoad:')
    s=replace(s,'unbind:\n   unbind_stage(device, PIPE_SHADER_FRAGMENT, &fbound);',
                'unbind:\n   native_draw_checkpoint(device,&native_phase_at,3);\n   unbind_stage(device, PIPE_SHADER_FRAGMENT, &fbound);')
    # Gallium constant bindings persist. Do not re-upload an unchanged unaligned
    # user constant range for every adjacent CA draw in the same transaction.
    s=replace(s,'static int\nbind_stage(','''static uint64_t native_now_ns(void);
static void native_invalidate_constants(struct rwa_device *d)
{
   memset(d->native_cb_valid,0,sizeof(d->native_cb_valid));
   d->native_upload_generation++;
}
static void
native_bind_constant(struct rwa_device *d, enum pipe_shader_type stage,unsigned slot,
                     const struct pipe_constant_buffer *cb)
{
   d->native_cb_calls++;
   struct pipe_constant_buffer resolved=*cb;
   if(d->in_command && cb->user_buffer && cb->buffer_size) {
      unsigned i=0;
      while(i<d->native_upload_count &&
         !(d->native_uploads[i].generation==d->native_upload_generation &&
           d->native_uploads[i].source==cb->user_buffer && d->native_uploads[i].bytes==cb->buffer_size))i++;
      if(i<d->native_upload_count) {
         if(d->native_uploads[i].copy &&
            memcmp(d->native_uploads[i].copy,cb->user_buffer,cb->buffer_size)==0) {
            resolved=d->native_uploads[i].cb;d->native_upload_hits++;
         } else {
            /* 2035: the same staging address can be reused with new bytes inside one command
             * (CoreAnimation setFragmentBytes on a stack buffer): compare the contents, never
             * return stale uniforms. */
            uint64_t began=native_now_ns();
            struct pipe_constant_buffer uploaded={.buffer_size=cb->buffer_size};
            u_upload_data(d->pipe->stream_uploader,0,cb->buffer_size,64,cb->user_buffer,
                          &uploaded.buffer_offset,&uploaded.buffer);
            d->native_upload_ns+=native_now_ns()-began;
            if(uploaded.buffer) {
               pipe_resource_reference(&d->native_uploads[i].cb.buffer,NULL);
               d->native_uploads[i].cb=uploaded;
               if(d->native_uploads[i].copy)memcpy(d->native_uploads[i].copy,cb->user_buffer,cb->buffer_size);
               d->native_upload_misses++;d->native_upload_bytes+=cb->buffer_size;
               resolved=uploaded;
            }
         }
      } else if(i<ARRAY_SIZE(d->native_uploads)) {
         uint64_t began=native_now_ns();
         struct pipe_constant_buffer uploaded={.buffer_size=cb->buffer_size};
         // Exactly freedreno's existing user-constant upload path, but retain
         // its aligned GPU range for other slots/stages/draws in this command.
         u_upload_data(d->pipe->stream_uploader,0,cb->buffer_size,64,cb->user_buffer,
                       &uploaded.buffer_offset,&uploaded.buffer);
         d->native_upload_ns+=native_now_ns()-began;
         if(uploaded.buffer) {
            d->native_uploads[i].source=cb->user_buffer;d->native_uploads[i].bytes=cb->buffer_size;
            d->native_uploads[i].copy=malloc(cb->buffer_size);
            if(d->native_uploads[i].copy)memcpy(d->native_uploads[i].copy,cb->user_buffer,cb->buffer_size);
            d->native_uploads[i].generation=d->native_upload_generation;d->native_uploads[i].cb=uploaded;
            d->native_upload_count++;d->native_upload_misses++;d->native_upload_bytes+=cb->buffer_size;
            resolved=uploaded;
         }
         // If allocation fails or the bounded cache is full, the original
         // driver path still handles this binding. Never return invented data.
      }
   }
   cb=&resolved;
   const struct pipe_constant_buffer *old=&d->native_cb[stage][slot];
   if(d->in_command && d->native_cb_valid[stage][slot] &&
      old->buffer==cb->buffer && old->user_buffer==cb->user_buffer &&
      old->buffer_offset==cb->buffer_offset && old->buffer_size==cb->buffer_size) {
      d->native_cb_reused++;return;
   }
   uint64_t began=native_now_ns();
   d->pipe->set_constant_buffer(d->pipe,stage,slot,false,cb);
   d->native_cb_ns+=native_now_ns()-began;
   d->native_cb[stage][slot]=*cb;d->native_cb_valid[stage][slot]=true;
}

static int
bind_stage(''')
    s=replace(s,'         pipe->set_constant_buffer(pipe, stage, r->index, false, &cb);',
                '         native_bind_constant(device,stage,r->index,&cb);')
    s=replace(s,'         if (r->write)\n            writable |= 1u << r->index;','''         if (r->write) {
            writable |= 1u << r->index;
            device->native_buffer_writes=true;
            native_invalidate_constants(device);
         }''')
    s=replace(s,'   const char *name = compute->info.entry_point ? compute->info.entry_point',
                '   native_invalidate_constants(device);\n   const char *name = compute->info.entry_point ? compute->info.entry_point')
    s=replace(s,'            size_t want = r->size && r->size <= left ? r->size : left;','''            size_t want = r->size && r->size <= left ? r->size : left;
            if(r->native_read_bytes && r->native_read_bytes<want) {
               device->native_uniform_trimmed++;
               device->native_uniform_trim_bytes+=want-r->native_read_bytes;
               want=r->native_read_bytes;
            }''')
    # GPU-only build. Keeping a CPU fallback here would disguise failed bring-up.
    s=replace(s,'   bool software = debug_get_bool_option("RWA_SOFTWARE", false);','   bool software = false;')
    s=replace(s,'   if (!device->screen)\n      device->screen = sw_screen_create(null_sw_create());','')
    s=s.replace('#include "target-helpers/inline_sw_helper.h"','').replace('#include "null/null_sw_winsys.h"','')
    s=replace(s,'      air_module_function_constants(compute->mem_ctx, bitcode, size, &constants);',
                '      native_constants(device, 2, compute->mem_ctx, bitcode, size, &constants);')
    s=replace(s,'      air_module_function_constants(mem_ctx, bitcode, size, &constants);',
                '      native_constants(device, 2, mem_ctx, bitcode, size, &constants);',count=2)
    s=replace(s,'      air_module_function_constants(render->mem_ctx, fragment_bitcode, fragment_size, &ffc);',
                '      native_constants(device, 1, render->mem_ctx, fragment_bitcode, fragment_size, &ffc);')
    s=replace(s,'         air_module_function_constants(render->mem_ctx, vertex_bitcode, vertex_size, &vfc);',
                '         native_constants(device, 0, render->mem_ctx, vertex_bitcode, vertex_size, &vfc);')
    s=replace(s,'   pipe->launch_grid(pipe, &grid);','   pipe->launch_grid(pipe, &grid);\n   native_compute_count++;\n   pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);')
    s=replace(s,'   int rc = finish_or_say_why(device, true, "dispatch", why, why_size);',
                '   int rc = device->in_command ? 0 : finish_or_say_why(device, true, "dispatch", why, why_size);')
    s=replace(s,'   rc = finish_or_say_why(device, true, "draw", why, why_size);',
                '   rc = device->in_command ? 0 : finish_or_say_why(device, true, "draw", why, why_size);')
    s=replace(s,'   pipe->set_framebuffer_state(pipe, &fb);', '''   bool same = device->in_command && device->batch_fb.width == fb.width &&
      device->batch_fb.height == fb.height && device->batch_fb.samples == fb.samples &&
      device->batch_fb.nr_cbufs == fb.nr_cbufs;
   for (unsigned i=0; same && i<fb.nr_cbufs; i++)
      same = device->batch_fb.cbufs[i] &&
             device->batch_fb.cbufs[i]->texture == fb.cbufs[i]->texture;
   if (same) same = (!fb.zsbuf && !device->batch_fb.zsbuf) ||
      (fb.zsbuf && device->batch_fb.zsbuf && fb.zsbuf->texture == device->batch_fb.zsbuf->texture);
   if (!same) {
      pipe->set_framebuffer_state(pipe, &fb);
      if(device->in_command)util_copy_framebuffer_state(&device->batch_fb,&fb);
   }''')
    s=replace(s,'   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });',
                '   if (!device->in_command) pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });')
    # Context and batch_fb own references when a draw is deferred.
    s=s.replace('pipe->surface_destroy(pipe, surf[i]);','pipe_surface_reference(&surf[i], NULL);')
    s=s.replace('pipe->surface_destroy(pipe, surf[j]);','pipe_surface_reference(&surf[j], NULL);')
    s=replace(s,'      pipe->surface_destroy(pipe, zsurf);','      pipe_surface_reference(&zsurf, NULL);')
    s=replace(s,'   if (!done) {\n      say(why, why_size,', '   if (!done) {\n      device->lost = true;\n      say(why, why_size,')
    # Do not destroy a timed-out context and its in-flight allocations.
    marker='rwa_device_close(struct rwa_device *device)\n{'
    s=replace(s,marker,marker+'\n   if(device && device->lost)return;\n   if(device)for(unsigned k=0;k<3;k++)for(unsigned i=0;i<device->constant_count[k];i++)free((void*)device->constants[k][i].name);')
    s=replace(s,'.depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = zs_format != 0,',
                '.depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = 1, .scissor = 1,')
    s=replace(s,'   /* The attachments of the pass must be the attachments the pipeline was compiled for:','''   if(device->lost) {say(why,why_size,"device lost");return -1;}
   if(draw->native_flags&1)for(unsigned i=0;i<4;i++) {
      if(!isfinite(draw->native_viewport[i]) || (i>=2 && draw->native_viewport[i]<0)) {
         say(why,why_size,"invalid viewport");return -1;
      }
   }
   /* The attachments of the pass must be the attachments the pipeline was compiled for:''')
    s=replace(s,'   pipe->set_viewport_states(pipe, 0, 1, &(struct pipe_viewport_state){', '''   float vx=0, vy=0, vw=w, vh=h;
   if(draw->native_flags&1) {
      vx=draw->native_viewport[0];vy=draw->native_viewport[1];
      vw=draw->native_viewport[2];vh=draw->native_viewport[3];
   }
   struct pipe_viewport_state native_vp_new={''')
    s=replace(s,'      .scale = { w / 2.0f, -(h / 2.0f), zfar - znear },\n      .translate = { w / 2.0f, h / 2.0f, znear } });', '''      .scale = { vw / 2.0f, -(vh / 2.0f), zfar - znear },
      .translate = { vx + vw / 2.0f, vy + vh / 2.0f, znear } };
   /* 2035: only touch viewport/scissor/blend state when it actually changed. Calling these every draw
    * dirtied Gallium state and forced freedreno to rebuild streaming scissor/blend state per draw
    * (draw_vbo_us 1.45 s / 23.6k draws in the liquid-glass animation window). */
   if(!device->native_vp_valid || memcmp(&device->native_vp,&native_vp_new,sizeof native_vp_new)) {
      pipe->set_viewport_states(pipe, 0, 1, &native_vp_new);
      device->native_vp=native_vp_new;device->native_vp_valid=true;
   }
   struct pipe_scissor_state scissor={.minx=0,.miny=0,.maxx=w,.maxy=h};
   if(draw->native_flags&2) {
      scissor.minx=MIN2(draw->native_scissor[0],w);scissor.miny=MIN2(draw->native_scissor[1],h);
      scissor.maxx=scissor.minx+MIN2(draw->native_scissor[2],w-scissor.minx);
      scissor.maxy=scissor.miny+MIN2(draw->native_scissor[3],h-scissor.miny);
   }
   if(!device->native_sc_valid || memcmp(&device->native_sc,&scissor,sizeof scissor)) {
      pipe->set_scissor_states(pipe,0,1,&scissor);
      device->native_sc=scissor;device->native_sc_valid=true;
   }
   if(draw->native_flags&4) {
      struct pipe_blend_color blend_color={.color={draw->native_blend[0],draw->native_blend[1],draw->native_blend[2],draw->native_blend[3]}};
      if(!device->native_bc_valid || memcmp(&device->native_bc,&blend_color,sizeof blend_color)) {
         pipe->set_blend_color(pipe,&blend_color);
         device->native_bc=blend_color;device->native_bc_valid=true;
      }
   }''')
    s=replace(s,'   if (!draw) {\n      say(why, why_size, "a draw with no description");\n      return -1;\n   }','   if (!draw) {\n      say(why, why_size, "a draw with no description");\n      return -1;\n   }\n   if (native_should_skip(fname))\n      return 0;')
    # Per-window fragment histogram for tuning (pass name, draws, pixels)
    s=replace(s,'   /* Everything each stage declares has to be bound, the same check a dispatch makes. */',
        '   { unsigned pw=w, ph=h; if(draw->native_flags&2) { pw=MIN2(draw->native_scissor[2],w); ph=MIN2(draw->native_scissor[3],h); }\n'
        '     native_pass_note(fname, pw, ph); }\n'
        '   /* Everything each stage declares has to be bound, the same check a dispatch makes. */')
    # Cache bound pipeline state objects: freedreno marks the state dirty on every bind, so
    # rebinding the same objects per draw re-emits them into the ring (draw_vbo_us).
    s=replace(s,'   pipe->bind_blend_state(pipe, render->blend);',
        '   if(device->native_blend!=render->blend) { pipe->bind_blend_state(pipe, render->blend); device->native_blend=render->blend; }')
    s=replace(s,'   pipe->bind_depth_stencil_alpha_state(pipe, draw->depth_stencil ? draw->depth_stencil->cso\n                                                                  : render->dsa);',
        '   { void *ndsa=draw->depth_stencil ? draw->depth_stencil->cso : render->dsa;\n'
        '     if(device->native_dsa!=ndsa) { pipe->bind_depth_stencil_alpha_state(pipe, ndsa); device->native_dsa=ndsa; } }')
    s=replace(s,'   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){\n      .ref_value = { (uint8_t)(draw->stencil_reference[0] & 0xff),\n                     (uint8_t)(draw->stencil_reference[1] & 0xff) } });',
        '   { unsigned char s0=(unsigned char)(draw->stencil_reference[0]&0xff), s1=(unsigned char)(draw->stencil_reference[1]&0xff);\n'
        '     if(!device->native_sref_valid || device->native_sref[0]!=s0 || device->native_sref[1]!=s1) {\n'
        '        pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){ .ref_value = { s0, s1 } });\n'
        '        device->native_sref[0]=s0; device->native_sref[1]=s1; device->native_sref_valid=true; } }')
    s=replace(s,'   pipe->bind_rasterizer_state(pipe, render->rast);\n   pipe->bind_vs_state(pipe, render->vs_cso);\n   pipe->bind_fs_state(pipe, render->fs_cso);',
        '   if(device->native_rast!=render->rast) { pipe->bind_rasterizer_state(pipe, render->rast); device->native_rast=render->rast; }\n'
        '   if(device->native_vs!=render->vs_cso) { pipe->bind_vs_state(pipe, render->vs_cso); device->native_vs=render->vs_cso; }\n'
        '   if(device->native_fs!=render->fs_cso) { pipe->bind_fs_state(pipe, render->fs_cso); device->native_fs=render->fs_cso; }')
    s=replace(s,'   pipe->bind_vertex_elements_state(pipe, render->velem);',
        '   if(device->native_velem!=render->velem) { pipe->bind_vertex_elements_state(pipe, render->velem); device->native_velem=render->velem; }')
    # Cull/fill are explicitly checked by frontend; don't silently ignore them.
    s+='\n#include "sweet_native_ext.c"\n'
    p.write_text(s)

# Asynchronous command completion. -commit hands the transaction to the GPU and
# returns; this thread polls the kernel fence (no Gallium access, no object
# lock while waiting) and completes command buffers in commit order. Completed
# handlers run outside the object lock: a handler that takes a CoreAnimation
# lock must not be able to deadlock against a render thread inside Metal.
NATIVE_COMPLETION=r'''
struct native_completion {
    struct native_completion *next;
    id commandBuffer;
    struct rwa_device *device;
    uint64_t fence, queued_ns;
};
static pthread_mutex_t native_completion_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t native_completion_ready=PTHREAD_COND_INITIALIZER;
static struct native_completion *native_completion_head,*native_completion_tail;
static uint64_t native_completion_now(void)
{
    struct timespec now;clock_gettime(CLOCK_MONOTONIC_RAW,&now);
    return (uint64_t)now.tv_sec*1000000000ull+now.tv_nsec;
}
static struct {
    uint64_t window,count,latency,latency_max,polls,handlers,failures;
} native_completion_stats;
static NSString *commandBuffer_label_of(id commandBuffer)
{
    return [commandBuffer respondsToSelector:@selector(label)] ? [commandBuffer label] : nil;
}
static bool native_fast_wait(void)
{
    static int on=-1;
    if(on<0) on=access("/var/local/sweet-native-fast-wait",F_OK)==0;
    return on==1;
}
static void native_completion_finish(struct native_completion *item)
{
    @autoreleasepool {
        char why[512]={0};
        const uint64_t began=native_completion_now();
        int rc;
        /* Each poll takes the kernel's GPU lock, which the render thread's
         * submits need too: back off 250 us -> 2 ms instead of a fixed 200 us
         * (CA commands run ~15-25 ms on the GPU). */
        useconds_t pause=250;
        /* iOS 26 (26b5h/26b5i): one command buffer per backboardd outlived the
         * old 2 s budget, the device was then marked lost and every later draw
         * refused (lock screen frozen, updating only on touch). Say so at 2 s,
         * keep waiting to 20 s, and say how long it took, so a slow job and a
         * hung GPU can be told apart. */
        bool slow=false;
        for(;;) {
            const uint64_t spent=native_completion_now()-began;
            const bool give_up=spent>=20000000000ull;
            if(!slow && spent>=2000000000ull) {
                slow=true;
                NSString *label=[commandBuffer_label_of(item->commandBuffer) retain];
                rw_print("command buffer completion: fence %llu still running after 2 s (label %s); waiting up to 20 s\n",
                         (unsigned long long)item->fence,label!=nil?[label UTF8String]:"(none)");
                [label release];
            }
            rc=rwa_command_poll(item->device,item->fence,give_up,why,sizeof why);
            native_completion_stats.polls++;
            if(rc!=1)break;
            if(!native_fast_wait()) {
                usleep(pause);
                if(pause<2000)pause*=2;
            }
        }
        if(slow && !rc)
            rw_print("command buffer completion: fence %llu finished after %llu ms\n",
                     (unsigned long long)item->fence,
                     (unsigned long long)((native_completion_now()-began)/1000000));
        if(rc)rw_print("command buffer completion: %s\n",why);
        dispatch_queue_t queue=NULL;
        id commandBuffer=item->commandBuffer;
        NSArray *completed=[(RedwoodMetalCommandBuffer *)commandBuffer nativeTakeCompleted:rc why:why queue:&queue];
        for(id handler in completed) {
            void (^block)(id)=(void (^)(id))handler;
            if(queue)dispatch_async(queue,^{block(commandBuffer);});
            else block(commandBuffer);
            native_completion_stats.handlers++;
        }
        [completed release];
        if(queue)dispatch_release(queue);
        const uint64_t done=native_completion_now(),waited=done-item->queued_ns;
        if(waited>15000000ull) {
            unsigned works=0;
            if([commandBuffer respondsToSelector:@selector(nativeWorkCount)])
                works=(unsigned)[(id)commandBuffer nativeWorkCount];
            NSString *slabel=commandBuffer_label_of(commandBuffer);
            native_perf_log_line("t=%llu SLOW fence=%llu us=%llu works=%u label=%s\n",
                (unsigned long long)(done/1000000),(unsigned long long)item->fence,
                (unsigned long long)(waited/1000),works,
                slabel!=nil?[slabel UTF8String]:"(none)");
        }
        native_completion_stats.count++;native_completion_stats.failures+=rc!=0;
        native_completion_stats.latency+=waited;
        if(waited>native_completion_stats.latency_max)native_completion_stats.latency_max=waited;
        if(!native_completion_stats.window)native_completion_stats.window=done;
        if(done-native_completion_stats.window>=5000000000ull) {
            const uint64_t n=native_completion_stats.count;
            native_perf_log_line("t=%llu AC win=%llu n=%llu lat_avg_us=%llu lat_max_us=%llu polls=%llu handlers=%llu fail=%llu wait_completed=%llu late_sched=%llu\n",
                (unsigned long long)(done/1000000),
                (unsigned long long)((done-native_completion_stats.window)/1000000),(unsigned long long)n,
                (unsigned long long)(n?native_completion_stats.latency/n/1000:0),
                (unsigned long long)(native_completion_stats.latency_max/1000),
                (unsigned long long)native_completion_stats.polls,(unsigned long long)native_completion_stats.handlers,
                (unsigned long long)native_completion_stats.failures,
                (unsigned long long)atomic_exchange(&native_wait_until_completed,0),native_late_scheduled_handlers);
            fprintf(stderr,"SweetNativeMetal: async completion window_ms=%llu completed=%llu latency_avg_us=%llu latency_max_us=%llu polls=%llu handlers=%llu failures=%llu wait_until_completed=%llu late_scheduled=%llu\n",
                (unsigned long long)((done-native_completion_stats.window)/1000000),(unsigned long long)n,
                (unsigned long long)(n?native_completion_stats.latency/n/1000:0),
                (unsigned long long)(native_completion_stats.latency_max/1000),
                (unsigned long long)native_completion_stats.polls,(unsigned long long)native_completion_stats.handlers,
                (unsigned long long)native_completion_stats.failures,
                (unsigned long long)atomic_exchange(&native_wait_until_completed,0),native_late_scheduled_handlers);
            memset(&native_completion_stats,0,sizeof native_completion_stats);
            native_completion_stats.window=done;
        }
        [commandBuffer release];
    }
}
/*
 * 26b8 black flicker (guess under test): CoreAnimation hands a frame to the display from the command buffer's
 * scheduled handler, as Apple's display engine waits for the GPU itself. Sweet's framebuffer copies (or flips to)
 * the surface at the next vsync without waiting, so a frame still being drawn reaches the panel half-rendered
 * (black). Scheduled handlers of an asynchronous commit are therefore delivered by the completion thread, just
 * before the completed handlers, once the fence has retired. /var/local/sweet-native-early-scheduled restores
 * delivery at submission.
 */
static bool native_late_scheduled(void)
{
    static int on=-1;
    if(on<0) {
        on=access("/var/local/sweet-native-early-scheduled",F_OK)!=0;
        fprintf(stderr,"SweetNativeMetal: scheduled handlers delivered %s\n",
                on?"after the GPU fence (late; /var/local/sweet-native-early-scheduled restores early)":"at submission (early)");
        native_perf_log_line("t=%llu MODE scheduled=%s\n",(unsigned long long)(native_completion_now()/1000000),on?"late":"early");
    }
    return on==1;
}
static void *native_completion_main(void *unused)
{
    (void)unused;
    pthread_setname_np("SweetNativeMetal completion");
    for(;;) {
        pthread_mutex_lock(&native_completion_lock);
        while(!native_completion_head)pthread_cond_wait(&native_completion_ready,&native_completion_lock);
        struct native_completion *item=native_completion_head;
        native_completion_head=item->next;
        if(!native_completion_head)native_completion_tail=NULL;
        pthread_mutex_unlock(&native_completion_lock);
        native_completion_finish(item);
        free(item);
    }
    return NULL;
}
/* Called once, under the object lock, by the first commit. */
static bool native_async_commits(void)
{
    static int enabled=-1;
    if(enabled>=0)return enabled;
    enabled=0;
    if(!access("/var/local/sweet-native-sync-commit",F_OK)) {
        rw_print("command buffers wait for the GPU at commit (/var/local/sweet-native-sync-commit)\n");
        return false;
    }
    pthread_attr_t attr;pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attr,QOS_CLASS_USER_INTERACTIVE,0);
    if(pthread_create(&thread,&attr,native_completion_main,NULL))
        rw_print("no completion thread; command buffers wait for the GPU at commit\n");
    else {
        enabled=1;
        rw_print("command buffers complete asynchronously on a completion thread "
                 "(create /var/local/sweet-native-sync-commit and restart backboardd to wait at commit)\n");
    }
    pthread_attr_destroy(&attr);
    return enabled;
}
static void native_completion_enqueue(id commandBuffer,struct rwa_device *device,uint64_t fence)
{
    struct native_completion *item=calloc(1,sizeof *item);
    if(!item) {
        /* No memory for the queue: complete it here, as a synchronous commit. */
        struct native_completion local={NULL,[commandBuffer retain],device,fence,native_completion_now()};
        native_completion_finish(&local);
        return;
    }
    item->commandBuffer=[commandBuffer retain];item->device=device;
    item->fence=fence;item->queued_ns=native_completion_now();
    pthread_mutex_lock(&native_completion_lock);
    if(native_completion_tail)native_completion_tail->next=item;
    else native_completion_head=item;
    native_completion_tail=item;
    pthread_cond_signal(&native_completion_ready);
    pthread_mutex_unlock(&native_completion_lock);
}
'''

def adapt_frontend(donor):
    src=donor/'userland/src'
    p=src/'redwoodmetal.m';s=p.read_text()
    begin=s.index('struct rwa_device;')
    end=s.index('_Static_assert(',begin)
    s=s[:begin]+'''#include "sweet_native_ext.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>

static bool native_async_commits(void);
static bool native_late_scheduled(void);
static unsigned long long native_late_scheduled_handlers;
static void native_perf_log_line(const char *fmt,...)
{
    int fd=open("/var/local/sweet-perf.log",O_WRONLY|O_APPEND|O_CREAT,0666);
    if(fd<0)return;
    static char tag[96];
    if(!tag[0])snprintf(tag,sizeof tag,"p=%s.%d ",getprogname(),(int)getpid());
    char buf[1024];int at=snprintf(buf,sizeof buf,"%s",tag);if(at<0)at=0;
    if(at>(int)sizeof buf-1)at=(int)sizeof buf-1;
    va_list ap;va_start(ap,fmt);
    int n=vsnprintf(buf+at,sizeof buf-(size_t)at,fmt,ap);va_end(ap);
    if(n>0) { int total=at+n; if(total>(int)sizeof buf-1)total=sizeof buf-1; ssize_t w=write(fd,buf,(size_t)total); (void)w; }
    close(fd);
}
static void native_completion_enqueue(id commandBuffer,struct rwa_device *device,uint64_t fence);
static _Atomic unsigned long long native_wait_until_completed;

'''+s[end:]
    # Resolve the same-build C ABI directly at load time. No weak or stale backend.
    s=replace(s,'\tmesa.handle = dlopen("/redwood/lib/libredwoodair.dylib", RTLD_NOW);',
                '\tmesa.handle = rwa_native_abi()==SWEET_NATIVE_METAL_ABI ? (void *)1 : NULL;')
    s,n=re.subn(r'\*\(void \*\*\)&mesa\.(\w+) = dlsym\(mesa.handle,\s*"(rwa_\w+)"\);',r'mesa.\1 = \2;',s)
    if n!=29:raise RuntimeError(f'incomplete symbol adaptation: {n}')
    s=s.replace('dlclose(mesa.handle);','/* backend is a required @loader_path dependency */')
    # Remove foreign kernel selectors: resource allocation must use this backend.
    begin=s.index('static bool\ngpu_param(');end=s.index('/* The kernel\'s gpu interface',begin)
    s=s[:begin]+'''static bool gpu_param(io_connect_t gpu, uint32_t which, uint64_t *value)
{
    (void)gpu;(void)which;(void)value;return false;
}

'''+s[end:]
    begin=s.index('\t/* The gpu this driver would actually drive.')
    end=s.index('\t/* The struct Metal reads',begin)
    s=s[:begin]+'''    _gpu=IO_OBJECT_NULL;
    char nativeWhy[512]={0};
    if(mesa_available())_mesa=mesa.device_open(nativeWhy,sizeof nativeWhy);
    if(!_mesa) {
        rw_print("native A618 backend unavailable: %s\\n",nativeWhy);
        [self release];return nil;
    }
    rw_print("native renderer %s; AIR -> NIR -> freedreno, no Vulkan\\n",mesa.device_name(_mesa));
    Dl_info nativeImage={0};
    if(dladdr((const void *)&rwa_render_draw,&nativeImage))
        rw_print("backend image %s base=%p\\n",nativeImage.dli_fname,nativeImage.dli_fbase);
    if(dladdr((const void *)&mesa_available,&nativeImage))
        rw_print("frontend image %s base=%p\\n",nativeImage.dli_fname,nativeImage.dli_fbase);

'''+s[end:]
    begin=s.index('\tif (gpu == IO_OBJECT_NULL || length == 0)',s.index('@implementation RedwoodMetalBuffer'))
    end=s.index('\n- (struct rwa_buffer *)mesaBuffer',begin)
    s=s[:begin]+'''    rw_print("native buffer allocation requires the AIR/freedreno backend\\n");
    [self release];return nil;
}
'''+s[end:]
    begin=s.index('\tif (_contents != NULL) {',s.index('@implementation RedwoodMetalBuffer'))
    end=s.index('\n\t[super dealloc];',begin)
    s=s[:begin]+s[end:]
    s=replace(s,'@property (readonly) struct rwa_buffer *mesaBuffer;', '@property (readonly) struct rwa_buffer *mesaBuffer;\n- (void *)contents;\n- (NSUInteger)length;')
    s=replace(s,'@interface RedwoodMetalCommandQueue : _MTLCommandQueue', '@interface RedwoodMetalCommandQueue : _MTLCommandQueue\n- (NSUInteger)maxCommandBufferCount;')
    s=replace(s,'\t    [[[MTLCommandQueueDescriptor alloc] init] autorelease];','''        [[[(NSClassFromString(@"MTLCommandQueueDescriptorInternal") ?: NSClassFromString(@"MTLCommandQueueDescriptor")) alloc] init] autorelease];
    if(!use){rw_print("Metal command queue descriptor unavailable\\n");return nil;}''')
    s=replace(s,'- (id)newCommandQueueWithDescriptor:(id)descriptor\n{','''- (id)newCommandQueue {
    return [self newCommandQueueWithDescriptor:nil];
}
- (id)newCommandQueueWithDescriptor:(id)descriptor
{''')
    # Increment and read were previously unsequenced in a logging macro.
    s=replace(s,'if ((++rw_times_ & (rw_times_ - 1)) == 0)', 'if ((rw_times_++, (rw_times_ & (rw_times_ - 1))) == 0)')
    # Real library and function objects retain exact specialization bytes.
    marker='@implementation RedwoodMetalDevice\n'
    s=replace(s,marker,'#include "SweetNativeLibrary.inc"\n\n'+marker)
    at=s.index('- (struct rwa_device *)mesaDevice',s.index(marker))
    s=s[:at]+'''- (id)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    NSData *data=[NSData dataWithContentsOfFile:path options:0 error:error];
    return data?[[SweetNativeLibrary alloc] initWithDevice:self data:data error:error]:nil;
}
- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    return [self newLibraryWithFile:[url path] error:error];
}
- (id)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if(!data){if(error)*error=native_error("empty metallib data");return nil;}
    const void *bytes=NULL;size_t length=0;
    dispatch_data_t mapped=dispatch_data_create_map(data,&bytes,&length);
    NSData *copy=[NSData dataWithBytes:bytes length:length];
    id library=[[SweetNativeLibrary alloc] initWithDevice:self data:copy error:error];
    dispatch_release(mapped);return library;
}
- (id)newDefaultLibrary {
    NSString *path=[[NSBundle mainBundle] pathForResource:@"default" ofType:@"metallib"];
    return path?[self newLibraryWithFile:path error:NULL]:nil;
}
- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSString *path=[bundle pathForResource:@"default" ofType:@"metallib"];
    if(!path){if(error)*error=native_error("bundle has no default.metallib");return nil;}
    return [self newLibraryWithFile:path error:error];
}
- (id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error {
    (void)source;(void)options;if(error)*error=native_error("Metal source compilation is unavailable; supply AIR/metallib");return nil;
}
'''+s[at:]
    # The exact call sites can be found by the C-ABI calls, with the descriptor's
    # function objects still in scope. Never replace specialized values with zeros.
    at=s.index('\tstruct rwa_render *render = mesa.render_create(')
    s=s[:at]+'''    char nativeWhy[512]={0};
    if(!native_specialize(_mesa,vertex,0,nativeWhy,sizeof nativeWhy) ||
       !native_specialize(_mesa,fragment,1,nativeWhy,sizeof nativeWhy))
        return [self fail:error with:[NSString stringWithUTF8String:nativeWhy]];
'''+s[at:]
    # Inspect compute context for its actual function variable name.
    pattern=r'(\tstruct rwa_compute \*compute = mesa\.compute_create\()'
    match=re.search(pattern,s)
    if not match:raise RuntimeError('missing compute create')
    at=match.start()
    s=s[:at]+'''    char nativeWhy[512]={0};
    if(!native_specialize(_mesa,function,2,nativeWhy,sizeof nativeWhy))
        return [self fail:error with:[NSString stringWithUTF8String:nativeWhy]];
'''+s[at:]
    s=replace(s,'\tif (mesa.module_argbufs(_mesa, [air bytes], [air length],','''    if(!native_specialize(_mesa,function,2,why,sizeof why)){rw_print("argument encoder: %s\\n",why);return nil;}
	if (mesa.module_argbufs(_mesa, [air bytes], [air length],''')
    # Hold every referenced object through the actual command-buffer fence.
    s=replace(s,'@implementation RedwoodMetalWork\n@end','''@implementation RedwoodMetalWork
- (void)dealloc {
    [pipeline release];[render release];[depth release];[depthStencilState release];[indexBuffer release];
    for(unsigned i=0;i<8;i++)[color[i] release];
    for(unsigned i=0;i<RW_MAX_BUFFERS;i++){[vertexBuffers[i] release];[buffers[i] release];[textures[i] release];[samplers[i] release];}
    [super dealloc];
}
@end''')
    s=replace(s,'\t[_work addObject:work];','''    [work->pipeline retain];[work->render retain];[work->depth retain];[work->depthStencilState retain];[work->indexBuffer retain];
    for(unsigned i=0;i<8;i++)[work->color[i] retain];
    for(unsigned i=0;i<RW_MAX_BUFFERS;i++){[work->vertexBuffers[i] retain];[work->buffers[i] retain];[work->textures[i] retain];[work->samplers[i] retain];}
\t[_work addObject:work];''')
    # Every commit is one context transaction. This initial implementation waits
    # once at commit, including on partial failure, before completion callbacks.
    s=replace(s,'\t_status = RW_CB_COMMITTED;\n\tfor (RedwoodMetalWork *work in _work) {', '''    if(_status>=RW_CB_COMMITTED){[self failWith:"command buffer committed twice"];return;}
    _status = RW_CB_COMMITTED;
    if(rwa_command_begin([[_queue device] mesaDevice],why,sizeof why)) {
        [self failWith:why];[self redwoodReturnSlot];[self redwoodDeliverHandlers];return;
    }
\tfor (RedwoodMetalWork *work in _work) {''')
    s=replace(s,'done:\n\t/* The queue\'s slot goes back here', '''done:
    {
        char completionWhy[512]={0};
        // A failed encoding still waits its submitted prefix before reporting.
        if(_status!=RW_CB_ERROR && native_async_commits()) {
            uint64_t nativeFence=0;
            if(rwa_command_submit([[_queue device] mesaDevice],&nativeFence,completionWhy,sizeof completionWhy))
                [self failWith:completionWhy];
            else {
                // Stays scheduled; the completion thread completes it.
                _nativePending=YES;
                native_completion_enqueue(self,[[_queue device] mesaDevice],nativeFence);
            }
        } else if(rwa_command_end([[_queue device] mesaDevice],completionWhy,sizeof completionWhy))
            [self failWith:completionWhy];
        else if(_status!=RW_CB_ERROR)_status=RW_CB_COMPLETED;
    }
\t/* The queue's slot goes back here''')
    s=replace(s,'\tif (_status == RW_CB_ERROR) {\n\t\treturn;\n\t}',
                '\tif (_status == RW_CB_ERROR || _status == RW_CB_COMPLETED) {\n\t\treturn;\n\t}\n    atomic_fetch_add(&native_wait_until_completed,1);')
    # Asynchronous commits: completed handlers belong to the completion thread,
    # which delivers them after the fence and outside the object lock.
    s=replace(s,'\tNSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */',
                '\tNSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */\n\tBOOL _nativePending;   /* submitted asynchronously, fence not yet retired */')
    s=replace(s,'\tNSArray *completed = _completed;\n\n\t_scheduled = nil;\n\t_completed = nil;',
                '\tNSArray *completed = _nativePending ? nil : _completed;\n'
                '    /* 26b8 flicker: kept for the completion thread, which delivers them after the fence (native_late_scheduled) */\n'
                '    if (_nativePending && native_late_scheduled()) scheduled = nil;\n'
                '    else _scheduled = nil;\n'
                '\tif (!_nativePending)\n\t\t_completed = nil;')
    s=replace(s,'- (void)redwoodDeliverHandlers\n{','''- (NSArray *)nativeTakeCompleted:(int)rc why:(const char *)why queue:(dispatch_queue_t *)queue
{
    NSArray *completed=_completed;
    if(_scheduled) {   /* late scheduled handlers first: Metal's order is scheduled, then completed */
        NSMutableArray *all=[_scheduled mutableCopy];
        if(completed)[all addObjectsFromArray:completed];
        native_late_scheduled_handlers+=[_scheduled count];
        [_scheduled release];[completed release];
        _scheduled=nil;completed=all;
    }
    _completed=nil;_nativePending=NO;
    if(rc)[self failWith:why];
    else if(_status!=RW_CB_ERROR)_status=RW_CB_COMPLETED;
    *queue=[_queue redwoodCompletionQueue];
    if(*queue)dispatch_retain(*queue);
    return completed;
}

- (NSUInteger)nativeWorkCount { return [_work count]; }

- (void)redwoodDeliverHandlers
{''')
    s=replace(s,'\tif (_status >= RW_CB_SCHEDULED) {\n\t\t[self redwoodDeliver:handler];\n\t\treturn;\n\t}\n\tif (_completed == nil)',
                '\tif (_status >= RW_CB_COMPLETED) {\n\t\t[self redwoodDeliver:handler];\n\t\treturn;\n\t}\n\tif (_completed == nil)')
    # Draw state is appended to the shared C ABI and recorded at encode time.
    s=replace(s,'\tBOOL hasDepthRange;','''\tBOOL hasDepthRange;
    float nativeViewport[4], nativeBlend[4];
    unsigned nativeScissor[4], nativeFlags;
    BOOL nativeClearOnly, nativeBarrier;
    unsigned nativeClearMask;
    float nativeClearColors[8][4];''')
    s=replace(s,'\tBOOL _hasDepthRange;','''\tBOOL _hasDepthRange;
    float _nativeViewport[4], _nativeBlend[4];
    unsigned _nativeScissor[4], _nativeFlags;
    unsigned _nativeClearMask;
    float _nativeClearColors[8][4];''')
    begin=s.index('- (void)setViewport:(MTLViewport)viewport\n{')
    end=s.index('/* The depth/stencil state,',begin)
    s=s[:begin]+'''- (void)setViewport:(MTLViewport)v {
    if(!isfinite(v.originX)||!isfinite(v.originY)||!isfinite(v.width)||!isfinite(v.height)||v.width<0||v.height<0||
       !isfinite(v.znear)||!isfinite(v.zfar)) {[_commandBuffer failWith:"invalid viewport"];return;}
    _nativeViewport[0]=v.originX;_nativeViewport[1]=v.originY;
    _nativeViewport[2]=v.width;_nativeViewport[3]=v.height;_nativeFlags|=1;
    _depthRange[0]=v.znear;_depthRange[1]=v.zfar;_hasDepthRange=YES;
}
- (void)setScissorRect:(MTLScissorRect)r {
    if(r.x>UINT32_MAX||r.y>UINT32_MAX||r.width>UINT32_MAX||r.height>UINT32_MAX){[_commandBuffer failWith:"scissor exceeds 32-bit range"];return;}
    _nativeScissor[0]=r.x;_nativeScissor[1]=r.y;_nativeScissor[2]=r.width;_nativeScissor[3]=r.height;_nativeFlags|=2;
}
- (void)setCullMode:(NSUInteger)mode {if(mode)[_commandBuffer failWith:"interface: culling is not implemented"];}
- (void)setFrontFacingWinding:(NSUInteger)mode {if(mode)[_commandBuffer failWith:"interface: non-default winding is not implemented"];}
- (void)setTriangleFillMode:(NSUInteger)mode {if(mode)[_commandBuffer failWith:"interface: wireframe is not implemented"];}

'''+s[end:]
    s=replace(s,'\t(void)r; (void)g; (void)b; (void)a;',
                '    _nativeBlend[0]=r;_nativeBlend[1]=g;_nativeBlend[2]=b;_nativeBlend[3]=a;_nativeFlags|=4;')
    s=replace(s,'\twork->hasDepthRange = _hasDepthRange;','''\twork->hasDepthRange = _hasDepthRange;
    memcpy(work->nativeViewport,_nativeViewport,sizeof _nativeViewport);
    memcpy(work->nativeScissor,_nativeScissor,sizeof _nativeScissor);
    memcpy(work->nativeBlend,_nativeBlend,sizeof _nativeBlend);
    work->nativeFlags=_nativeFlags;
    work->nativeClearMask=_nativeClearMask;
    memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);
    _nativeClearMask=0;_clears=NO;_clearsDepth=NO;_clearsStencil=NO;''')
    s=replace(s,'\t\t.fragment_buffer_table_count = work->count,','''\t\t.fragment_buffer_table_count = work->count,
        .native_flags=work->nativeFlags,
        .native_viewport={work->nativeViewport[0],work->nativeViewport[1],work->nativeViewport[2],work->nativeViewport[3]},
        .native_scissor={work->nativeScissor[0],work->nativeScissor[1],work->nativeScissor[2],work->nativeScissor[3]},
        .native_blend={work->nativeBlend[0],work->nativeBlend[1],work->nativeBlend[2],work->nativeBlend[3]},''')
    # Independent attachment clear values and exactly one clear per pass.
    s=replace(s,'\t\tif (i == 0 && [attachment loadAction] == MTLLoadActionClear) {',
                '\t\tif ([attachment loadAction] == MTLLoadActionClear) {')
    s=replace(s,'\t\t\t_clears = YES;', '''            _nativeClearMask|=1u<<i;
            _nativeClearColors[i][0]=c.red;_nativeClearColors[i][1]=c.green;
            _nativeClearColors[i][2]=c.blue;_nativeClearColors[i][3]=c.alpha;
\t\t\t_clears = YES;''')
    # Clear via Gallium before the first draw. EndEncoding records clear-only passes.
    s=replace(s,'\t\tif (work->render != nil) {','''        if(work->nativeBarrier) {
            if(rwa_barrier([[_queue device] mesaDevice],why,sizeof why)){[self failWith:why];goto done;}
            continue;
        }
        if(work->nativeClearMask || work->clearsDepth || work->clearsStencil) {
            struct rwa_texture *targets[8]={0};
            for(unsigned i=0;i<work->colorCount;i++)targets[i]=[work->color[i] mesaTexture];
            if(rwa_clear([[_queue device] mesaDevice],targets,work->colorCount,work->nativeClearMask,
                         work->nativeClearColors,[work->depth mesaTexture],
                         work->clearsDepth?&work->clearDepth:NULL,work->clearsStencil?&work->clearStencil:NULL,
                         why,sizeof why)){[self failWith:why];goto done;}
        }
        if(work->nativeClearOnly)continue;
\t\tif (work->render != nil) {''')
    s=replace(s,'\t\t.clear_color = work->clears ? work->clearColor : NULL,','\t\t.clear_color = NULL,')
    s=replace(s,'\t\t.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,','\t\t.clear_depth = NULL,')
    s=replace(s,'\t\t.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,','\t\t.clear_stencil = NULL,')
    marker='- (void)endEncoding\n{\n\t[super endEncoding];\n}'
    # first is render encoder, second compute: only edit first.
    at=s.index(marker)
    s=s[:at]+s[at:].replace(marker,'''- (void)endEncoding
{
    if(_nativeClearMask || _clearsDepth || _clearsStencil) {
        RedwoodMetalWork *work=[RedwoodMetalWork new];work->nativeClearOnly=YES;
        work->colorCount=_colorCount;for(unsigned i=0;i<8;i++)work->color[i]=_color[i];
        work->nativeClearMask=_nativeClearMask;memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);
        work->depth=_depth;work->clearDepth=_clearDepth;work->clearStencil=_clearStencil;
        work->clearsDepth=_clearsDepth;work->clearsStencil=_clearsStencil;
        [_commandBuffer recordWork:work];[work release];
        _nativeClearMask=0;_clearsDepth=NO;_clearsStencil=NO;
    }
    [super endEncoding];
}''',1)
    at=s.index('- (void)recordWork:(RedwoodMetalWork *)work\n{')
    s=s[:at]+'''- (void)nativeRecordBarrier {
    RedwoodMetalWork *work=[RedwoodMetalWork new];work->nativeBarrier=YES;
    [self recordWork:work];[work release];
}
'''+s[at:]
    # Barriers became necessary once draws stopped waiting individually. Keep
    # their ordering in the recorded command stream, not at encoding time.
    edits=[]
    for m in re.finditer(r'(?m)^- \(void\)memoryBarrier',s):
        brace=s.index('{',m.start());end=s.index('}',brace)
        edits.append((brace+1,end,' [_commandBuffer nativeRecordBarrier]; '))
    for begin,end,body in reversed(edits):s=s[:begin]+body+s[end:]
    for operation in ('encodeSignalEvent','encodeWaitForEvent'):
        old='- (void)'+operation+':(id)event value:(uint64_t)value { (void)event; (void)value; }'
        new='- (void)'+operation+':(id)event value:(uint64_t)value { (void)value;if(event)[self failWith:"interface: shared events are not implemented"]; }'
        s=replace(s,old,new)
    # Errors encountered during encoding must survive commit.
    s=replace(s,'    if(_status>=RW_CB_COMMITTED){[self failWith:"command buffer committed twice"];return;}',
                '    if(_status==RW_CB_ERROR){[self redwoodReturnSlot];[self redwoodDeliverHandlers];return;}\n    if(_status>=RW_CB_COMMITTED){[self failWith:"command buffer committed twice"];return;}')
    # 26b9b: YCbCr plane views (wallpaper, app snapshots): a view of a format-500 IOSurface texture is that plane
    # imported again from the same surface -- R8 is plane 0, RG8 plane 1, format 500 itself the slice's plane.
    s=replace(s,'''{
	(void)format; (void)type; (void)levels; (void)slices;
	RW_ONCE("a texture view is not implemented (the compiler library has no "
		"call that makes a second texture over the same memory); nil\\n");
	return nil;
}''','''{
	extern int rwd_ycbcr_plane_size(void *, unsigned long, unsigned *, unsigned *);
	unsigned long plane = format == 10 ? 0 : format == 30 ? 1 : (unsigned long)slices.location;
	unsigned pw = 0, ph = 0;
	static unsigned views_told;
	if (views_told++ < 48)
		rw_print("texture view: format %lu type %lu levels %lu+%lu slices %lu+%lu of shape format %u %ux%u%s\\n",
		         (unsigned long)format, (unsigned long)type, (unsigned long)levels.location,
		         (unsigned long)levels.length, (unsigned long)slices.location, (unsigned long)slices.length,
		         _shape.pixel_format, _shape.width, _shape.height, _nativeSurface ? " (IOSurface)" : "");
	/* 26b9c: a view of any texture of a YCbCr surface, whatever format it was made with */
	if (_nativeSurface && (format == 10 || format == 30 || format == 500) &&
	    levels.location == 0 && levels.length <= 1 && slices.length <= 1 && slices.location <= 1 &&
	    rwd_ycbcr_plane_size((void *)_nativeSurface, plane, &pw, &ph)) {
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
		                                                                             width:pw height:ph mipmapped:NO];
		d.usage = (MTLTextureUsage)_shape.usage;
		static unsigned told;
		if (told++ < 8)
			rw_print("YCbCr plane view: format %lu type %lu slices %lu+%lu -> plane %lu %ux%u\\n",
			         (unsigned long)format, (unsigned long)type, (unsigned long)slices.location,
			         (unsigned long)slices.length, plane, pw, ph);
		return [(id)_owner newTextureWithDescriptor:d iosurface:(void *)_nativeSurface plane:plane];
	}
	/* 26b9c: a whole-texture view in the same format or its sRGB/linear twin (refused before: "format 80 type 2
	 * shape format 80"): an IOSurface texture is imported again in that format; another texture in its own
	 * format is the texture itself. */
	const unsigned sf = _shape.pixel_format;
	const bool twin = format == sf || (sf == 80 && format == 81) || (sf == 81 && format == 80) ||
	                  (sf == 70 && format == 71) || (sf == 71 && format == 70);
	if (twin && levels.location == 0 && levels.length == (_shape.mip_levels ? _shape.mip_levels : 1) &&
	    slices.location == 0 && slices.length <= 1 && type == _shape.type) {
		if (_nativeSurface) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
			                                                                             width:_shape.width height:_shape.height mipmapped:NO];
			d.usage = (MTLTextureUsage)_shape.usage;
			return [(id)_owner newTextureWithDescriptor:d iosurface:(void *)_nativeSurface plane:0];
		}
		if (format == sf)
			return [self retain];
	}
	static unsigned refused;
	if (refused++ < 16)
		rw_print("a texture view is not implemented; nil (format %lu type %lu levels %lu+%lu slices %lu+%lu, "
		         "shape format %u type %u)\\n", (unsigned long)format, (unsigned long)type,
		         (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
		         (unsigned long)slices.length, sf, _shape.type);
	return nil;
}''')
    s=replace(s,'- (id)iosurface                    { return nil; }',
                '- (id)iosurface                    { return (id)_nativeSurface; }')
    s=replace(s,'\tstruct rwa_texture_shape _shape;','\tstruct rwa_texture_shape _shape;\n    CFTypeRef _nativeSurface;')
    # keep exact IOSurface object for Metal's iosurface accessor as well as winsys ownership
    # Locate the creation/wrapping code in the donor and add via object_setIvar is
    # unnecessary: private ivars are available to a category setter below.
    begin=s.index('- (NSString *)name\n{',s.index('@implementation RedwoodMetalDevice'))
    end=s.index('\n/*',begin)
    s=s[:begin]+'''- (NSString *)name
{
    return @"Adreno 618 (Sweet Native Metal)";
}
'''+s[end:]
    s=replace(s,'@property (readonly) struct rwa_texture *mesaTexture;',
                '@property (readonly) struct rwa_texture *mesaTexture;\n- (void)nativeAttachSurface:(void *)surface;')
    begin=s.index('\treturn [[RedwoodMetalTexture alloc] initWithRedwoodDevice:self',s.index('- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:'))
    end=s.index('\n}',begin)
    s=s[:begin]+'''    RedwoodMetalTexture *result=[[RedwoodMetalTexture alloc] initWithRedwoodDevice:self texture:texture shape:&shape];
    [result nativeAttachSurface:s];return result;'''+s[end:]
    # 26c2: pitch-misaligned IOSurface (87x87 RGhA pitch 704, Adreno needs 128-byte rows):
    # import a padded copy and answer -iosurface with it.
    s=replace(s,'''	if (texture == NULL) {
		RW_AGAIN("no drawable: %s\\n", why);
		return nil;
	}''','''	void *padded_surface = NULL;
	if (texture == NULL) {
		extern void *rwd_surface_padded(void *, unsigned);
		padded_surface = rwd_surface_padded(s, shape.pixel_format == 115 ? 128 : 64);
		if (padded_surface) {
			texture = rwd_texture_for_surface(_mesa, padded_surface, p,
				(const struct rwd_texture_shape *)&shape, &took, why, sizeof(why));
			if (texture != NULL) s = padded_surface;
			else { CFRelease(padded_surface); padded_surface = NULL; }
		}
	}
	if (texture == NULL) {
		RW_AGAIN("no drawable: %s\\n", why);
		return nil;
	}''')
    s=replace(s,'''    [result nativeAttachSurface:s];return result;''',
        '''    [result nativeAttachSurface:s];if (padded_surface) CFRelease(padded_surface);return result;''')
    at=s.index('+ (void)load',s.index('@implementation RedwoodMetalTexture'))
    s=s[:at]+'''- (void)nativeAttachSurface:(void *)surface {
    if(_nativeSurface)CFRelease(_nativeSurface);
    _nativeSurface=surface?CFRetain(surface):NULL;
}
'''+s[at:]
    begin=s.index('- (void)dealloc',s.index('@implementation RedwoodMetalTexture'))
    at=s.index('\n\t[super dealloc];',begin)
    s=s[:at]+'\n    if(_nativeSurface)CFRelease(_nativeSurface);'+s[at:]
    # Resources retain their owning device even when the application releases it.
    for cls in ('RedwoodMetalBuffer','RedwoodMetalTexture','RedwoodMetalComputePipeline','RedwoodMetalRenderPipeline','RedwoodMetalArgumentEncoder','RedwoodMetalCommandQueue'):
        begin=s.index('@implementation '+cls)
        end=s.index('\n@end',begin)
        part=s[begin:end]
        part=part.replace('_owner = device;','_owner = [device retain];')
        if '_owner = [device retain];' in part:
            part=part.replace('[super dealloc];','[_owner release];[super dealloc];')
        s=s[:begin]+part+s[end:]
    # Never globally replace methods on Apple's function class. Native functions
    # implement their own argument-encoder entrypoints.
    at=s.index('static void\nensure_function_encoder(void)\n{')
    s=s[:at]+'''static void
ensure_function_encoder(void)
{
    /* SweetNativeFunction owns this API; no process-wide Objective-C swizzle. */
}
'''
    s+=NATIVE_COMPLETION
    s=s.replace('RedwoodMetal','SweetNativeMetal')
    s=s.replace('redwoodmetal[','SweetNativeMetal[')
    # Draw log (frontend/SweetNativeDrawLog.inc): /var/local/sweet-native-drawlog.
    s=replace(s,'static struct {\n\tvoid *handle;','#include "SweetNativeDrawLog.inc"\n\nstatic struct {\n\tvoid *handle;')
    s=replace(s,'\treturn [[SweetNativeMetalRenderPipeline alloc] initWithRedwoodDevice:self\n',
        '\tnative_drawlog_remember(render, [[descriptor label] UTF8String],\n'
        '\t    vertex != nil ? [[vertex name] UTF8String] : "(generated)", [[fragment name] UTF8String], descriptor);\n'
        '\treturn [[SweetNativeMetalRenderPipeline alloc] initWithRedwoodDevice:self\n')
    s=replace(s,'\tif (mesa.render_draw([work->render render], &draw, why, size) != 0) {',
        '\tconst unsigned dl = native_drawlog_next();\n'
        '\tunsigned gdump = 0;\n'
        '\t{\n'
        '\t\tif (dl)\n'
        '\t\t\tnative_drawlog_draw(dl, [work->render render], (unsigned)work->primitive,\n'
        '\t\t\t    (unsigned)work->vertexStart, (unsigned)work->vertexCount, work->indexBuffer != nil,\n'
        '\t\t\t    (unsigned)work->indexType, (size_t)work->indexBufferOffset, (unsigned)work->instanceCount,\n'
        '\t\t\t    work->color, work->colorCount, work->depth, work->depthStencilState != nil,\n'
        '\t\t\t    work->stencilReference[0], work->textures, work->textureCount);\n'
        '\t\tif (dl)\n'
        '\t\t\tnative_drawlog_detail(dl, [work->render render], work->colorCount ? work->color[0] : nil,\n'
        '\t\t\t    (unsigned)work->vertexStart, (unsigned)work->vertexCount, work->indexBuffer,\n'
        '\t\t\t    (unsigned)work->indexType, (size_t)work->indexBufferOffset, work->baseVertex,\n'
        '\t\t\t    work->vertexBuffers, work->vertexBufferOffsets, work->vertexBufferCount,\n'
        '\t\t\t    work->buffers, work->bufferOffsets, work->count);\n'
        '\t\tnative_drawlog_where(dl, (const void *)self, work->colorCount ? work->color[0] : nil, work->nativeFlags,\n'
        '\t\t    work->nativeScissor, work->nativeClearMask, work->colorCount ? work->nativeColorLevel[0] : 0);\n'
        '\t\tnative_glass_noinf([work->render render], work->buffers, work->bufferOffsets, work->count);\n'
        '\t\tgdump = native_glass_dump_before([[_queue device] mesaDevice], [work->render render], work->textures, work->textureCount, work->colorCount ? work->color[0] : nil);\n'
        '\t}\n'
        '\tif (mesa.render_draw([work->render render], &draw, why, size) != 0) {')
    # iOS 26 (26b6g): -setThreadgroupMemoryLength:atIndex: reaches the dispatch (air_metal.h rwa_bindings
    # threadgroup_bytes; this file uses the shared header by now).
    s=replace(s,'\tunsigned groups[3], size[3];\n}\n@end',
                '\tunsigned groups[3], size[3];\n\tunsigned threadgroupBytes;\n}\n@end')
    s=replace(s,'@implementation SweetNativeMetalComputeEncoder {\n',
                '@implementation SweetNativeMetalComputeEncoder {\n\tNSUInteger _threadgroupLength;\n')
    s=replace(s,'\t(void)length; (void)index;   /* only what the shader declares is given, for now */\n',
                '\tif (index == 0)\n'
                '\t\t_threadgroupLength = length;\n'
                '\telse\n'
                '\t\trw_print("threadgroup memory at index %lu is not supported (only 0)\\n", (unsigned long)index);\n')
    s=replace(s,'\twork->size[2] = (unsigned)size.depth;\n',
                '\twork->size[2] = (unsigned)size.depth;\n\twork->threadgroupBytes = (unsigned)_threadgroupLength;\n')
    s=replace(s,'\t\t\t.samplers = samplers, .sampler_count = work->samplerCount,\n\t\t};\n',
                '\t\t\t.samplers = samplers, .sampler_count = work->samplerCount,\n'
                '\t\t\t.threadgroup_bytes = work->threadgroupBytes,\n\t\t};\n')
    # iOS 26 (26b6e): backboardd aborted 4x "Metal failed to build compute pipeline" with nothing in the log,
    # because a refused pipeline's reason only went into the NSError. Say it (first 64 per process).
    s=replace(s,'- (id)fail:(NSError **)error with:(NSString *)reason\n{\n',
        '- (id)fail:(NSError **)error with:(NSString *)reason\n{\n'
        '\tstatic unsigned told;\n'
        '\tif (told++ < 64)\n'
        '\t\trw_print("pipeline refused: %s\\n", reason != nil ? [reason UTF8String] : "(no reason)");\n')
    s=replace(s,'\tstruct rwa_compute *compute = mesa.compute_create(_mesa, [air bytes], [air length],\n',
        '\trw_print("compute pipeline for %s\\n", [[function name] UTF8String]);\n'
        '\tstruct rwa_compute *compute = mesa.compute_create(_mesa, [air bytes], [air length],\n')
    # DRAWTIME (frontend/SweetNativeDrawLog.inc, iOS 26 slow frames): a timed draw log flushes and waits per draw.
    s=replace(s,'\t\trw_print("the draw failed: %s\\n", why);\n\t\t[self failWith:why];\n\t\treturn NO;\n\t}\n\treturn YES;\n}\n',
        '\t\trw_print("the draw failed: %s\\n", why);\n\t\t[self failWith:why];\n\t\treturn NO;\n\t}\n'
        '\tnative_glass_dump_after([[_queue device] mesaDevice], gdump, work->colorCount ? work->color[0] : nil);\n'
        '\tif (dl && native_drawlog_time_on) {\n'
        '\t\tstruct timespec t0, t1;\n'
        '\t\tchar fwhy[256] = {0};\n'
        '\t\tclock_gettime(CLOCK_MONOTONIC, &t0);\n'
        '\t\tconst int frc = mesa.finish([[_queue device] mesaDevice], fwhy, sizeof(fwhy));\n'
        '\t\tclock_gettime(CLOCK_MONOTONIC, &t1);\n'
        '\t\tfprintf(stderr, "SweetNativeMetal: DRAWTIME %u %lld us%s%s\\n", dl,\n'
        '\t\t        (long long)((t1.tv_sec - t0.tv_sec) * 1000000LL + (t1.tv_nsec - t0.tv_nsec) / 1000),\n'
        '\t\t        frc ? " finish failed: " : "", frc ? fwhy : "");\n'
        '\t}\n'
        '\treturn YES;\n}\n')
    # CoreImage (iconservicesagent) calls the one-argument view method; it returned nil
    # silently and CoreImage inserted it into an array -> NSInvalidArgumentException crash
    # (no icons when the cache misses, e.g. at another canvas size). Forward it to the
    # adapted 4-argument view, which handles whole-texture twins and logs refusals.
    s=replace(s,'- (id)newTextureViewWithPixelFormat:(NSUInteger)format { (void)format; return nil; }',
        '- (id)newTextureViewWithPixelFormat:(NSUInteger)format {\n'
        '\tNSRange lv = NSMakeRange(0, _shape.mip_levels ? _shape.mip_levels : 1);\n'
        '\tNSRange sl = NSMakeRange(0, _shape.array_length ? _shape.array_length : 1);\n'
        '\treturn [self newTextureViewWithPixelFormat:format textureType:_shape.type levels:lv slices:sl];\n'
        '}')
    # 26c4: RenderBox asks for an MTLHeap (newHeapWithDescriptor:) and got nil, then did
    # only clears (FE draws=0) and fell back to its software renderer, so IconRendering
    # refused serialization (TextureIOError.usingSoftwareRenderer) and icons never rendered.
    # A heap that delegates allocations to the device is enough for RenderBox.
    s=replace(s,'- (id)newHeapWithDescriptor:(id)descriptor { (void)descriptor; return nil; }',
        '- (id)newHeapWithDescriptor:(id)descriptor { '
        'rw_print("heap requested size=%lu type=%lu storage=%lu\\n", (unsigned long)(descriptor ? [descriptor size] : 0), '
        '(unsigned long)(descriptor ? [descriptor type] : 0), (unsigned long)(descriptor ? [descriptor storageMode] : 0)); '
        'return [[SweetNativeMetalHeap alloc] initWithDevice:self descriptor:descriptor]; }')
    s=s.replace("@implementation SweetNativeMetalDevice", '\n@interface SweetNativeMetalHeap : NSObject <MTLHeap> {\n    id _owner;\n    NSUInteger _heapSize, _used;\n    MTLHeapType _type;\n    MTLStorageMode _storageMode;\n    MTLCPUCacheMode _cpuCacheMode;\n    MTLHazardTrackingMode _hazard;\n    MTLResourceOptions _options;\n    NSString *_label;\n}\n- (id)initWithDevice:(id)device descriptor:(id)descriptor;\n@end\n@implementation SweetNativeMetalDevice', 1)
    s+='@implementation SweetNativeMetalHeap\n- (id)initWithDevice:(id)device descriptor:(id)descriptor\n{\n    self = [super init];\n    if (self == nil) return nil;\n    _owner = [device retain];\n    _heapSize = descriptor ? [descriptor size] : 0;\n    _type = descriptor ? (MTLHeapType)[descriptor type] : MTLHeapTypeAutomatic;\n    _storageMode = descriptor ? (MTLStorageMode)[descriptor storageMode] : MTLStorageModeShared;\n    _cpuCacheMode = descriptor ? (MTLCPUCacheMode)[descriptor cpuCacheMode] : MTLCPUCacheModeDefaultCache;\n    _hazard = descriptor ? (MTLHazardTrackingMode)[descriptor hazardTrackingMode] : MTLHazardTrackingModeDefault;\n    _options = descriptor ? (MTLResourceOptions)[descriptor resourceOptions] : (MTLResourceOptions)MTLStorageModeShared;\n    return self;\n}\n- (void)dealloc { [_label release]; [_owner release]; [super dealloc]; }\n- (id)newTextureWithDescriptor:(id)d { return [(id)_owner newTextureWithDescriptor:d]; }\n- (id)newTextureWithDescriptor:(id)d offset:(NSUInteger)o { (void)o; return [(id)_owner newTextureWithDescriptor:d]; }\n- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)opt { return [(id)_owner newBufferWithLength:len options:opt]; }\n- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)opt offset:(NSUInteger)o { (void)o; return [(id)_owner newBufferWithLength:len options:opt]; }\n- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)a { (void)a; return _heapSize; }\n- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return s; }\n- (NSUInteger)size { return _heapSize; }\n- (NSUInteger)usedSize { return _used; }\n- (NSUInteger)currentAllocatedSize { return _heapSize; }\n- (MTLHeapType)type { return _type; }\n- (MTLStorageMode)storageMode { return _storageMode; }\n- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }\n- (MTLHazardTrackingMode)hazardTrackingMode { return _hazard; }\n- (MTLResourceOptions)resourceOptions { return _options; }\n- (NSString *)label { return _label; }\n- (void)setLabel:(NSString *)l { [_label release]; _label = [l copy]; }\n@end\n'
    p.write_text(s)
    shutil.copy2(NATIVE/'frontend/SweetNativeLibrary.inc',src/'SweetNativeLibrary.inc')
    shutil.copy2(NATIVE/'frontend/SweetNativeDrawLog.inc',src/'SweetNativeDrawLog.inc')
    shutil.copy2(NATIVE/'frontend/SweetNativeDrawable.m',src/'redwooddrawable.m')
    # The donor includes structs by hand in two files; only the drawable shim's
    # geometry record remains local. The AIR header itself is shared above.
    return p

def adapt_blit(path):
    # 26c: a real MTLBlitCommandEncoder (frontend/SweetNativeBlit.inc). The donor answered -blitCommandEncoder
    # with nil, so QuartzCore's backdrop copies (Liquid Glass, Control Centre, dock blur) were messages to nil
    # and the effects sampled never-written textures (USER: grey glass, no blur). Copies are recorded as work
    # and run in order at commit through backend/sweet_native_ext.c (rwa_copy_texture, rwa_generate_mipmaps,
    # rwa_copy_buffer, rwa_fill_buffer).
    s=path.read_text()
    s=replace(s,'    BOOL nativeClearOnly, nativeBarrier;\n',
        '    BOOL nativeClearOnly, nativeBarrier;\n'
        '    unsigned nativeBlit;   /* 1 texture copy, 2 mipmaps, 3 buffer copy, 4 buffer fill; color[0]/color[1] = src/dst */\n'
        '    unsigned blitSrcSlice, blitSrcLevel, blitDstSlice, blitDstLevel, blitSrcOrigin[3], blitSize[3], blitDstOrigin[3];\n'
        '    size_t blitSrcOffset, blitDstOffset, blitBytes;\n'
        '    uint8_t blitValue;\n')
    s=replace(s,'        if(work->nativeBarrier) {\n',
        '        if(work->nativeBlit) {\n'
        '            struct rwa_device *md=[[_queue device] mesaDevice];int brc=0;\n'
        '            switch(work->nativeBlit){\n'
        '            case 1: brc=rwa_copy_texture(md,[work->color[0] mesaTexture],work->blitSrcSlice,work->blitSrcLevel,work->blitSrcOrigin,\n'
        '                                         work->blitSize,[work->color[1] mesaTexture],work->blitDstSlice,work->blitDstLevel,\n'
        '                                         work->blitDstOrigin,why,sizeof why);break;\n'
        '            case 2: brc=rwa_generate_mipmaps(md,[work->color[0] mesaTexture],why,sizeof why);break;\n'
        '            case 3: brc=rwa_copy_buffer(md,[work->color[0] mesaBuffer],work->blitSrcOffset,[work->color[1] mesaBuffer],\n'
        '                                        work->blitDstOffset,work->blitBytes,why,sizeof why);break;\n'
        '            case 4: brc=rwa_fill_buffer(md,[work->color[0] mesaBuffer],work->blitDstOffset,work->blitBytes,work->blitValue,why,sizeof why);break;\n'
        '            }\n'
        '            if(brc){rw_print("the blit failed: %s\\n",why);[self failWith:why];goto done;}\n'
        '            continue;\n'
        '        }\n'
        '        if(work->nativeBarrier) {\n')
    s=replace(s,'- (id)blitCommandEncoder          { return nil; }',
        '- (id)blitCommandEncoder          { return native_blit_encoder_new(self); }\n'
        '- (id)blitCommandEncoderWithDescriptor:(id)descriptor { (void)descriptor; return native_blit_encoder_new(self); }')
    s=replace(s,'@implementation SweetNativeMetalCommandBuffer {',
        'static id native_blit_encoder_new(id commandBuffer);\n@implementation SweetNativeMetalCommandBuffer {')
    s+='\n#include "SweetNativeBlit.inc"\n'
    path.write_text(s)
    shutil.copy2(NATIVE/'frontend/SweetNativeBlit.inc',path.parent/'SweetNativeBlit.inc')

def adapt_attachment_levels(donor, frontend):
    # 26c (USER: Liquid Glass grey): render passes ignored MTLRenderPassColorAttachmentDescriptor.level/.slice and
    # always drew into mip level 0. QuartzCore's blur builds a mip chain (pass n renders level n, samples level
    # n-1), so every pass overwrote level 0 with samples of never-written levels: the glass backdrop texture
    # dumped as all zeros (/var/local/sweet-glass-dump). Draws and clears now target the attachment's level/layer.
    air=donor/'tools/mesa/air'
    p=air/'air_metal.h';s=p.read_text()
    s=replace(s,'    unsigned native_flags; /* bit0 viewport, bit1 scissor, bit2 blend */',
        '    unsigned native_flags; /* bit0 viewport, bit1 scissor, bit2 blend */\n'
        '    unsigned native_color_level[8], native_color_layer[8]; /* 26c: attachment level/slice */')
    p.write_text(s)
    p=air/'air_metal.c';s=p.read_text()
    s=replace(s,'static uint64_t native_now_ns(void);\nstatic void native_draw_checkpoint(',
        'static struct pipe_surface *\n'
        'native_render_surface_at(struct rwa_texture *texture, unsigned level, unsigned layer)\n'
        '{\n'
        '   struct pipe_surface tmpl = { .format = texture->res->format };\n'
        '   tmpl.u.tex.level = level;\n'
        '   tmpl.u.tex.first_layer = layer;\n'
        '   tmpl.u.tex.last_layer = layer;\n'
        '   return texture->device->pipe->create_surface(texture->device->pipe, texture->res, &tmpl);\n'
        '}\n\n'
        'static uint64_t native_now_ns(void);\nstatic void native_draw_checkpoint(')
    s=replace(s,'''      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (i == 0) {''','''      const unsigned lv = draw->native_color_level[i];
      if (lv > t->res->last_level) {
         say(why, why_size, "colour attachment %u is level %u of a texture with %u levels", i, lv,
             t->res->last_level + 1);
         return -1;
      }
      unsigned tw = u_minify(t->shape.width, lv);
      unsigned th = u_minify(t->shape.height ? t->shape.height : 1, lv);
      if (i == 0) {''')
    # Metal renders a pass with attachments of different sizes into the smallest common area (renderTargetWidth/
    # Height = the minimum); QuartzCore's blur draws into level n of attachment 0 with attachment 1 at full size
    # (26c: "colour attachment 1 is 256x192 and attachment 0 is 128x96" -> dropped passes -> flicker).
    s=replace(s,'''      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }''','''      } else {
         w = MIN2(w, tw);
         h = MIN2(h, th);
      }''')
    s=replace(s,'''      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",''','''      } else if (tw < w || th < h) {
         say(why, why_size, "the depth attachment is %ux%u, smaller than the colour area %ux%u",''')
    s=replace(s,'      surf[i] = native_render_surface(draw->color[i]);\n',
        '      surf[i] = (draw->native_color_level[i] || draw->native_color_layer[i])\n'
        '         ? native_render_surface_at(draw->color[i], draw->native_color_level[i], draw->native_color_layer[i])\n'
        '         : native_render_surface(draw->color[i]);\n')
    s=replace(s,'             device->batch_fb.cbufs[i]->texture == fb.cbufs[i]->texture;\n',
        '             device->batch_fb.cbufs[i]->texture == fb.cbufs[i]->texture &&\n'
        '             device->batch_fb.cbufs[i]->u.tex.level == fb.cbufs[i]->u.tex.level &&\n'
        '             device->batch_fb.cbufs[i]->u.tex.first_layer == fb.cbufs[i]->u.tex.first_layer;\n')
    p.write_text(s)
    s=frontend.read_text()
    s=replace(s,'    float nativeClearColors[8][4];\n',
        '    float nativeClearColors[8][4];\n    unsigned nativeColorLevel[8], nativeColorLayer[8];   /* 26c */\n')
    s=replace(s,'    float _nativeClearColors[8][4];\n',
        '    float _nativeClearColors[8][4];\n    unsigned _nativeColorLevel[8], _nativeColorLayer[8];   /* 26c */\n')
    s=replace(s,'\t\t_color[i] = texture;\n',
        '\t\t_color[i] = texture;\n'
        '\t\t_nativeColorLevel[i] = (unsigned)[attachment level];\n'
        '\t\t_nativeColorLayer[i] = (unsigned)([texture textureType] == MTLTextureType3D ? [attachment depthPlane]\n'
        '\t\t                                                                         : [attachment slice]);\n')
    s=replace(s,'    memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);\n    _nativeClearMask=0;',
        '    memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);\n'
        '    memcpy(work->nativeColorLevel,_nativeColorLevel,sizeof _nativeColorLevel);\n'
        '    memcpy(work->nativeColorLayer,_nativeColorLayer,sizeof _nativeColorLayer);\n    _nativeClearMask=0;')
    s=replace(s,'work->nativeClearMask=_nativeClearMask;memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);',
        'work->nativeClearMask=_nativeClearMask;memcpy(work->nativeClearColors,_nativeClearColors,sizeof _nativeClearColors);\n'
        '        memcpy(work->nativeColorLevel,_nativeColorLevel,sizeof _nativeColorLevel);'
        'memcpy(work->nativeColorLayer,_nativeColorLayer,sizeof _nativeColorLayer);')
    s=replace(s,'        .native_flags=work->nativeFlags,\n',
        '        .native_flags=work->nativeFlags,\n'
        '        .native_color_level={work->nativeColorLevel[0],work->nativeColorLevel[1],work->nativeColorLevel[2],work->nativeColorLevel[3],\n'
        '                             work->nativeColorLevel[4],work->nativeColorLevel[5],work->nativeColorLevel[6],work->nativeColorLevel[7]},\n'
        '        .native_color_layer={work->nativeColorLayer[0],work->nativeColorLayer[1],work->nativeColorLayer[2],work->nativeColorLayer[3],\n'
        '                             work->nativeColorLayer[4],work->nativeColorLayer[5],work->nativeColorLayer[6],work->nativeColorLayer[7]},\n')
    s=replace(s,'work->clearsDepth?&work->clearDepth:NULL,work->clearsStencil?&work->clearStencil:NULL,\n                         why,sizeof why)',
        'work->clearsDepth?&work->clearDepth:NULL,work->clearsStencil?&work->clearStencil:NULL,\n'
        '                         work->nativeColorLevel,work->nativeColorLayer,why,sizeof why)')
    frontend.write_text(s)

def adapt_level_views(donor, frontend):
    # 26c: texture views of a level/layer range (QuartzCore's blur samples and renders single mip levels: "a texture
    # view is not implemented; nil (format 80 type 2 levels 1+1 ...)" -> the deeper blur and the dock/App Library
    # glass platters were drawn from nil). A view shares the parent's pipe_resource with a base level/layer that
    # sampling, image, render-surface, read/write, copy and mipmap paths add (backend rwa_texture_view).
    air=donor/'tools/mesa/air'
    p=air/'air_metal.c';s=p.read_text()
    s=replace(s,'   bool shader_read, shader_write;\n};',
        '   bool shader_read, shader_write;\n'
        '   unsigned native_base_level, native_levels, native_base_layer, native_layers;   /* 26c views (0 levels = whole) */\n};')
    s=replace(s,'            u_sampler_view_default_template(&tmpl, t->res, t->res->format);\n',
        '            u_sampler_view_default_template(&tmpl, t->res, t->res->format);\n'
        '            if (t->native_levels) {\n'
        '               tmpl.u.tex.first_level = t->native_base_level;\n'
        '               tmpl.u.tex.last_level = t->native_base_level + t->native_levels - 1;\n'
        '            }\n'
        '            if (t->native_layers) {\n'
        '               tmpl.u.tex.first_layer = t->native_base_layer;\n'
        '               tmpl.u.tex.last_layer = t->native_base_layer + t->native_layers - 1;\n'
        '            }\n')
    s=replace(s,'            .u.tex.level = 0,','            .u.tex.level = t->native_base_level,')
    s=replace(s,'         texture->res, &(struct pipe_surface){ .format = texture->res->format });',
        '         texture->res, &(struct pipe_surface){ .format = texture->res->format,\n'
        '            .u.tex.level = texture->native_base_level, .u.tex.first_layer = texture->native_base_layer,\n'
        '            .u.tex.last_layer = texture->native_base_layer });')
    s=replace(s,'   tmpl.u.tex.level = level;\n   tmpl.u.tex.first_layer = layer;\n   tmpl.u.tex.last_layer = layer;\n',
        '   tmpl.u.tex.level = level + texture->native_base_level;\n'
        '   tmpl.u.tex.first_layer = layer + texture->native_base_layer;\n'
        '   tmpl.u.tex.last_layer = layer + texture->native_base_layer;\n')
    s=replace(s,'      if (lv > t->res->last_level) {','      if (lv + t->native_base_level > t->res->last_level) {')
    s=replace(s,'''                  size_t stride, char *why, size_t why_size)
{
   struct pipe_box box;
   size_t row;
''','''                  size_t stride, char *why, size_t why_size)
{
   struct pipe_box box;
   size_t row;
   level += texture->native_base_level;   /* 26c views */
   layer += texture->native_base_layer;
''')
    s=replace(s,'''{
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_box box;
   size_t row;
''','''{
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_box box;
   size_t row;
   level += texture->native_base_level;   /* 26c views */
   layer += texture->native_base_layer;
''')
    p.write_text(s)
    s=frontend.read_text()
    s=replace(s,'\tstatic unsigned refused;\n','''	/* 26c: a level/slice range in the same format (QuartzCore's blur reads and renders single mip levels) */
	if (format == sf && !_nativeSurface && levels.length >= 1 && (type == _shape.type || (type == 2 && _shape.type == 3))) {
		char vwhy[256] = { 0 };
		const unsigned nsl = slices.length ? (unsigned)slices.length : 1;
		struct rwa_texture *v = rwa_texture_view(_texture, (unsigned)levels.location, (unsigned)levels.length,
		                                         (unsigned)slices.location, nsl, vwhy, sizeof vwhy);
		if (v) {
			struct rwa_texture_shape vs = _shape;
			vs.width = _shape.width >> levels.location ? _shape.width >> levels.location : 1;
			vs.height = _shape.height >> levels.location ? _shape.height >> levels.location : 1;
			vs.mip_levels = (unsigned)levels.length;
			vs.array_length = nsl;
			vs.type = (unsigned)type;
			static unsigned made;
			if (made++ < 8)
				rw_print("texture view made: levels %lu+%lu slices %lu+%u of %ux%u -> %ux%u\\n", (unsigned long)levels.location,
				         (unsigned long)levels.length, (unsigned long)slices.location, nsl, _shape.width, _shape.height, vs.width, vs.height);
			return [[SweetNativeMetalTexture alloc] initWithRedwoodDevice:_owner texture:v shape:&vs];
		}
		rw_print("texture view refused by the backend: %s\\n", vwhy);
	}
	static unsigned refused;
''')
    frontend.write_text(s)

def serialize_methods(path):
    s=path.read_text()
    support='''
// Gallium has one context per device. Serialize all object entrypoints, not just
// commits, because pipeline creation and CPU texture transfers also use it.
static pthread_mutex_t nativeObjectLock;
static pthread_once_t nativeLockOnce=PTHREAD_ONCE_INIT;
static void nativeLockInit(void){pthread_mutexattr_t a;pthread_mutexattr_init(&a);pthread_mutexattr_settype(&a,PTHREAD_MUTEX_RECURSIVE);pthread_mutex_init(&nativeObjectLock,&a);pthread_mutexattr_destroy(&a);}
static int nativeLock(void){pthread_once(&nativeLockOnce,nativeLockInit);pthread_mutex_lock(&nativeObjectLock);return 0;}
static void nativeUnlock(int *unused){(void)unused;pthread_mutex_unlock(&nativeObjectLock);}
#define NATIVE_OBJECT_LOCK __attribute__((cleanup(nativeUnlock))) int nativeGuard = nativeLock()
'''
    at=s.index('static struct {\n\tvoid *handle;')
    s=s[:at]+support+s[at:]
    # Only definitions, not @interface declarations. A method's next semicolon
    # appears before its opening brace for declarations.
    insert=[]
    for m in re.finditer(r'(?m)^[+-] \(',s):
        brace=s.find('{',m.start());semi=s.find(';',m.start())
        if brace>=0 and (semi<0 or brace<semi):
            signature=s[m.start():brace]
            # Apple's command-buffer constructor waits for a queue slot. Holding
            # this lock across that wait would prevent another thread's commit
            # from returning a slot. These factories do not access Gallium.
            if 'initWithRedwoodQueue:' in signature or re.match(r'- \(id\)commandBuffer(?:\s|WithUnretainedReferences)',signature):
                continue
            insert.append(brace+1)
    for at in reversed(insert):s=s[:at]+' NATIVE_OBJECT_LOCK; '+s[at:]
    path.write_text(s)
    p=path.parent/'SweetNativeLibrary.inc';s=p.read_text();insert=[]
    for m in re.finditer(r'(?m)^[+-] \(',s):
        brace=s.find('{',m.start());semi=s.find(';',m.start())
        if brace>=0 and (semi<0 or brace<semi):insert.append(brace+1)
    for at in reversed(insert):s=s[:at]+' NATIVE_OBJECT_LOCK; '+s[at:]
    p.write_text(s)

def adapt_ssbo_offsets(donor):
    # 26b9e: compute_average_luma / compute_sum_luma (CA's luminance analysis, e.g. lock-screen legibility) bind a
    # `device` buffer at offsets such as 144; A6xx fetches SSBOs at multiples of 64, so every dispatch was refused
    # (~830 per boot). Such a binding is now served through an aligned shadow: the region is copied into a fresh
    # buffer on the GPU before the dispatch/draw and, when the shader may write it, copied back after it, both on
    # the same context so they are ordered with the work.
    p=donor/'tools/mesa/air'/'air_metal.c';s=p.read_text()
    s=replace(s,"""   if (r->kind == AIR_RESOURCE_DEVICE_BUFFER &&
       offset % device->ssbo_offset_align != 0) {""","""   if (r->kind == AIR_RESOURCE_DEVICE_BUFFER &&
       offset % device->ssbo_offset_align != 0 && offset % 4 != 0) {   /* aligned shadow below (26b9e) */""")
    s=replace(s,"""struct rwa_bound {
   unsigned num_ssbo, num_views, num_images, num_samplers;
};""","""struct rwa_bound {
   unsigned num_ssbo, num_views, num_images, num_samplers;
   /* `device` buffers bound at an offset this GPU cannot fetch from: served from an aligned copy */
   unsigned num_shadow;
   struct { struct pipe_resource *tmp, *dst; unsigned offset, size; bool write; } shadow[PIPE_MAX_SHADER_BUFFERS];
};""")
    s=replace(s,"""         sb[r->index].buffer_offset = (unsigned)boffset;
         sb[r->index].buffer_size = b->size - MIN2(b->size, boffset);
""","""         sb[r->index].buffer_offset = (unsigned)boffset;
         sb[r->index].buffer_size = b->size - MIN2(b->size, boffset);
         if (boffset % device->ssbo_offset_align && bound->num_shadow < ARRAY_SIZE(bound->shadow) &&
             sb[r->index].buffer_size) {
            const unsigned size = sb[r->index].buffer_size;
            struct pipe_resource *tmp = pipe_buffer_create(device->screen, PIPE_BIND_SHADER_BUFFER,
                                                           PIPE_USAGE_DEFAULT, size);
            if (!tmp) {
               say(why, why_size, "%s: no memory for an aligned copy of buffer %u (%u bytes)", name,
                   r->index, size);
               return -1;
            }
            struct pipe_box box = { .x = (int)boffset, .width = (int)size, .height = 1, .depth = 1 };
            pipe->resource_copy_region(pipe, tmp, 0, 0, 0, 0, b->res, 0, &box);
            const unsigned k = bound->num_shadow++;
            bound->shadow[k].tmp = tmp;
            bound->shadow[k].dst = b->res;
            bound->shadow[k].offset = (unsigned)boffset;
            bound->shadow[k].size = size;
            bound->shadow[k].write = r->write;
            sb[r->index].buffer = tmp;
            sb[r->index].buffer_offset = 0;
            static unsigned told;
            if (told++ < 8)
               fprintf(stderr, "SweetNativeMetal: %s: buffer %u at offset %zu served from an aligned copy (%u bytes%s)\\n",
                       name, r->index, boffset, size, r->write ? ", copied back" : "");
         }
""")
    s=replace(s,"""             const struct rwa_bound *bound)
{
   if (device->in_command) {""","""             const struct rwa_bound *bound)
{
   /* the aligned copies first, whatever else waits: the writes go back to where Metal bound them */
   for (unsigned k = 0; k < bound->num_shadow; k++) {
      struct pipe_resource *tmp = bound->shadow[k].tmp;
      if (bound->shadow[k].write) {
         struct pipe_box box = { .x = 0, .width = (int)bound->shadow[k].size, .height = 1, .depth = 1 };
         device->pipe->resource_copy_region(device->pipe, bound->shadow[k].dst, 0, bound->shadow[k].offset,
                                            0, 0, tmp, 0, &box);
      }
      pipe_resource_reference(&tmp, NULL);
   }
   if (device->in_command) {""")
    p.write_text(s)
    # 26b9e (setting a wallpaper): apply_color_opcode also reads its GammaLUTs `device` pointer on a runtime opcode
    # branch while the caller passes a null one under a function constant -> "a load through a null pointer" ->
    # backboardd abort. As with a null texture: a load through a null pointer is zero, a store through one nothing.
    p=donor/'tools/mesa/air'/'air_to_nir.c';s=p.read_text()
    s=replace(s,"""   default:
      return air_error(c, "instruction: a load through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler"), NULL;
   }""","""   case AIR_PTR_NONE:
      res = nir_imm_zero(&c->b, comps, bits);
      break;
   default:
      return air_error(c, "instruction: a load through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler"), NULL;
   }""")
    s=replace(s,"""   default:
      return air_error(c, "instruction: a store through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler");
   }""","""   case AIR_PTR_NONE:
      return true;   /* a store through a null pointer (26b9e: CA's runtime-dead branches) */
   default:
      return air_error(c, "instruction: a store through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler");
   }""")
    p.write_text(s)

def adapt_glass_debug(donor):
    # Diagnostic (off without /var/local/sweet-glass-dbg): bisects the glass_background_no_bleed fragment.
    air=donor/'tools/mesa/air'
    shutil.copy2(NATIVE/'backend/air_glass_debug.inc',air/'air_glass_debug.inc')
    p=air/'air_metal.c';s=p.read_text()
    s=replace(s,'#include "air_stage_link.inc"\n','#include "air_stage_link.inc"\n#include "air_glass_debug.inc"\n')
    s=replace(s,"""   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);
""","""   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);
   native_glass_debug(fs, render->finfo.entry_point);   /* after the shapes: its extra reads are not the module's */
""")
    s=replace(s,"""         views[r->index] = t->view;
""","""         native_glass_view_log(stage, r->index, t->res, t->view, t);
         views[r->index] = t->view;
""")
    s=replace(s,'#include <time.h>\n','#include <time.h>\n#include <unistd.h>\n')
    p.write_text(s)

def adapt_bicubic_sampler(donor):
    # 26cI: with the GPU, SpringBoard's RenderBox builds sampler states with MTLSamplerMinMagFilter 2 (bicubic, which
    # newer Metal has and A618 does not) and aborts "unable to allocate sampler state" when the device answers nil.
    # Sample it as linear, the closest filter this GPU has (air_run does the same for filter::bicubic in a shader).
    p=donor/'tools/mesa/air'/'air_metal.c';s=p.read_text()
    s=replace(s,"""   if (st->min_filter > RWA_FILTER_LINEAR || st->mag_filter > RWA_FILTER_LINEAR) {
""","""   /* sweet: MTLSamplerMinMagFilter 2 (bicubic) is sampled as linear; A618 has no bicubic filter */
   const unsigned sweet_min_filter = st->min_filter == 2 ? RWA_FILTER_LINEAR : st->min_filter;
   const unsigned sweet_mag_filter = st->mag_filter == 2 ? RWA_FILTER_LINEAR : st->mag_filter;
   if (sweet_min_filter > RWA_FILTER_LINEAR || sweet_mag_filter > RWA_FILTER_LINEAR) {
""")
    s=replace(s,"""      .min_img_filter = st->min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
""","""      .min_img_filter = sweet_min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
""")
    s=replace(s,"""      .mag_img_filter = st->mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
""","""      .mag_img_filter = sweet_mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
""")
    p.write_text(s)

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('donor',type=Path,help='disposable export of the pinned donor')
    args=parser.parse_args()
    adapt_backend(args.donor)
    adapt_ssbo_offsets(args.donor)
    frontend=adapt_frontend(args.donor)
    adapt_blit(frontend)
    adapt_attachment_levels(args.donor, frontend)
    adapt_level_views(args.donor, frontend)
    adapt_glass_debug(args.donor)
    adapt_bicubic_sampler(args.donor)
    serialize_methods(frontend)
    print('Prepared native Sweet Metal sources:',args.donor)

if __name__=='__main__':main()
