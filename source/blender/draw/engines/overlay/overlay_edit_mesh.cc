/* SPDX-FileCopyrightText: 2019 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 */

#include "DRW_render.hh"

#include "ED_view3d.hh"

#include "DNA_mesh_types.h"

#include "BKE_customdata.hh"
#include "BKE_editmesh.hh"
#include "BKE_mesh_types.hh"
#include "BKE_object.hh"

#include "BLI_vector.hh"

#include "draw_cache_impl.hh"
#include "draw_manager_text.hh"

#include "GPU_immediate.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"

#include "overlay_private.hh"

#define OVERLAY_EDIT_TEXT \
  (V3D_OVERLAY_EDIT_EDGE_LEN | V3D_OVERLAY_EDIT_FACE_AREA | V3D_OVERLAY_EDIT_FACE_ANG | \
   V3D_OVERLAY_EDIT_EDGE_ANG | V3D_OVERLAY_EDIT_INDICES)

static constexpr const char *BEAMNG_PROXY_NODE_ATTR = "beamng_node_is_proxy";
static constexpr const char *BEAMNG_EDGE_SEMANTIC_ATTR = "beamng_edge_semantic_type";
static constexpr const char *BEAMNG_FACE_SEMANTIC_ATTR = "beamng_face_semantic_type";

enum {
  BEAMNG_EDGE_SEMANTIC_BEAM = 1,
  BEAMNG_EDGE_SEMANTIC_TRIANGLE_BOUNDARY = 2,
  BEAMNG_EDGE_SEMANTIC_RELATIONSHIP = 3,
};

static blender::Vector<Object *> g_beamng_semantic_overlay_objects;

static int beamng_int_attr_offset(const CustomData *data,
                                  const char *name,
                                  eCustomDataType *r_type)
{
  const eCustomDataType types[] = {CD_PROP_BOOL, CD_PROP_INT32, CD_PROP_INT8};
  for (const eCustomDataType type : types) {
    const int offset = CustomData_get_offset_named(data, type, name);
    if (offset != -1) {
      *r_type = type;
      return offset;
    }
  }
  *r_type = CD_PROP_INT32;
  return -1;
}

template<typename BMElement>
static int beamng_int_attr_value(const BMElement *element,
                                 const int offset,
                                 const eCustomDataType type,
                                 const int fallback)
{
  if (offset == -1) {
    return fallback;
  }
  const void *value = BM_ELEM_CD_GET_VOID_P(element, offset);
  if (value == nullptr) {
    return fallback;
  }
  if (type == CD_PROP_BOOL) {
    return *static_cast<const bool *>(value) ? 1 : 0;
  }
  if (type == CD_PROP_INT8) {
    return int(*static_cast<const int8_t *>(value));
  }
  return *static_cast<const int *>(value);
}

static bool beamng_edit_mesh_has_semantic_attrs(BMesh *bm)
{
  eCustomDataType type;
  return beamng_int_attr_offset(&bm->vdata, BEAMNG_PROXY_NODE_ATTR, &type) != -1 ||
         beamng_int_attr_offset(&bm->edata, BEAMNG_EDGE_SEMANTIC_ATTR, &type) != -1 ||
         beamng_int_attr_offset(&bm->pdata, BEAMNG_FACE_SEMANTIC_ATTR, &type) != -1;
}

static void beamng_overlay_draw_edges(BMesh *bm,
                                      const int edge_offset,
                                      const eCustomDataType edge_type,
                                      const int semantic_code,
                                      const float color[4],
                                      const uint pos)
{
  int edge_count = 0;
  BMIter iter;
  BMEdge *edge;
  BM_ITER_MESH (edge, &iter, bm, BM_EDGES_OF_MESH) {
    if (beamng_int_attr_value(edge, edge_offset, edge_type, BEAMNG_EDGE_SEMANTIC_RELATIONSHIP) ==
        semantic_code)
    {
      edge_count++;
    }
  }
  if (edge_count == 0) {
    return;
  }
  immUniformColor4fv(color);
  immBegin(GPU_PRIM_LINES, edge_count * 2);
  BM_ITER_MESH (edge, &iter, bm, BM_EDGES_OF_MESH) {
    if (beamng_int_attr_value(edge, edge_offset, edge_type, BEAMNG_EDGE_SEMANTIC_RELATIONSHIP) !=
        semantic_code)
    {
      continue;
    }
    immVertex3fv(pos, edge->v1->co);
    immVertex3fv(pos, edge->v2->co);
  }
  immEnd();
}

static void beamng_overlay_draw_faces(BMesh *bm,
                                      const int face_offset,
                                      const eCustomDataType face_type,
                                      const uint pos)
{
  if (face_offset == -1) {
    return;
  }
  int tri_count = 0;
  BMIter iter;
  BMFace *face;
  BM_ITER_MESH (face, &iter, bm, BM_FACES_OF_MESH) {
    if (face->len == 3 && beamng_int_attr_value(face, face_offset, face_type, 0) == 1) {
      tri_count++;
    }
  }
  if (tri_count == 0) {
    return;
  }
  const float color[4] = {0.05f, 0.75f, 1.0f, 0.16f};
  immUniformColor4fv(color);
  immBegin(GPU_PRIM_TRIS, tri_count * 3);
  BM_ITER_MESH (face, &iter, bm, BM_FACES_OF_MESH) {
    if (face->len != 3 || beamng_int_attr_value(face, face_offset, face_type, 0) != 1) {
      continue;
    }
    BMLoop *loop = BM_FACE_FIRST_LOOP(face);
    immVertex3fv(pos, loop->v->co);
    immVertex3fv(pos, loop->next->v->co);
    immVertex3fv(pos, loop->next->next->v->co);
  }
  immEnd();
}

static void beamng_overlay_draw_points(BMesh *bm,
                                       const int proxy_offset,
                                       const eCustomDataType proxy_type,
                                       const bool proxy_points,
                                       const float color[4],
                                       const uint pos)
{
  int point_count = 0;
  BMIter iter;
  BMVert *vert;
  BM_ITER_MESH (vert, &iter, bm, BM_VERTS_OF_MESH) {
    const bool is_proxy = beamng_int_attr_value(vert, proxy_offset, proxy_type, 0) != 0;
    if (is_proxy == proxy_points) {
      point_count++;
    }
  }
  if (point_count == 0) {
    return;
  }
  immUniform4fv("color", color);
  immBegin(GPU_PRIM_POINTS, point_count);
  BM_ITER_MESH (vert, &iter, bm, BM_VERTS_OF_MESH) {
    const bool is_proxy = beamng_int_attr_value(vert, proxy_offset, proxy_type, 0) != 0;
    if (is_proxy == proxy_points) {
      immVertex3fv(pos, vert->co);
    }
  }
  immEnd();
}

static void beamng_overlay_draw_proxy_crosses(BMesh *bm,
                                              const int proxy_offset,
                                              const eCustomDataType proxy_type,
                                              const float color[4],
                                              const uint pos)
{
  if (proxy_offset == -1) {
    return;
  }

  int proxy_count = 0;
  BMIter iter;
  BMVert *vert;
  BM_ITER_MESH (vert, &iter, bm, BM_VERTS_OF_MESH) {
    if (beamng_int_attr_value(vert, proxy_offset, proxy_type, 0) != 0) {
      proxy_count++;
    }
  }
  if (proxy_count == 0) {
    return;
  }

  const float size = 0.035f;
  immUniformColor4fv(color);
  immBegin(GPU_PRIM_LINES, proxy_count * 6);
  BM_ITER_MESH (vert, &iter, bm, BM_VERTS_OF_MESH) {
    if (beamng_int_attr_value(vert, proxy_offset, proxy_type, 0) == 0) {
      continue;
    }
    immVertex3f(pos, vert->co[0] - size, vert->co[1], vert->co[2]);
    immVertex3f(pos, vert->co[0] + size, vert->co[1], vert->co[2]);
    immVertex3f(pos, vert->co[0], vert->co[1] - size, vert->co[2]);
    immVertex3f(pos, vert->co[0], vert->co[1] + size, vert->co[2]);
    immVertex3f(pos, vert->co[0], vert->co[1], vert->co[2] - size);
    immVertex3f(pos, vert->co[0], vert->co[1], vert->co[2] + size);
  }
  immEnd();
}

static void beamng_overlay_draw_semantic_edit_mesh(Object *ob)
{
  Mesh &mesh = *static_cast<Mesh *>(ob->data);
  BMEditMesh *em = mesh.runtime->edit_mesh.get();
  if (em == nullptr || em->bm == nullptr || !beamng_edit_mesh_has_semantic_attrs(em->bm)) {
    return;
  }

  eCustomDataType proxy_type, edge_type, face_type;
  const int proxy_offset = beamng_int_attr_offset(&em->bm->vdata, BEAMNG_PROXY_NODE_ATTR, &proxy_type);
  const int edge_offset = beamng_int_attr_offset(
      &em->bm->edata, BEAMNG_EDGE_SEMANTIC_ATTR, &edge_type);
  const int face_offset = beamng_int_attr_offset(
      &em->bm->pdata, BEAMNG_FACE_SEMANTIC_ATTR, &face_type);

  GPU_blend(GPU_BLEND_ALPHA);
  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  GPU_depth_mask(false);
  GPU_matrix_push();
  GPU_matrix_mul(ob->object_to_world().ptr());

  GPU_line_width(2.0f);
  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", GPU_COMP_F32, 3, GPU_FETCH_FLOAT);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);

  beamng_overlay_draw_faces(em->bm, face_offset, face_type, pos);
  if (edge_offset != -1) {
    const float relation_color[4] = {0.55f, 0.55f, 0.55f, 0.85f};
    const float boundary_color[4] = {1.0f, 0.82f, 0.12f, 0.95f};
    const float beam_color[4] = {0.1f, 0.95f, 0.32f, 1.0f};
    beamng_overlay_draw_edges(
        em->bm, edge_offset, edge_type, BEAMNG_EDGE_SEMANTIC_RELATIONSHIP, relation_color, pos);
    beamng_overlay_draw_edges(em->bm,
                              edge_offset,
                              edge_type,
                              BEAMNG_EDGE_SEMANTIC_TRIANGLE_BOUNDARY,
                              boundary_color,
                              pos);
    beamng_overlay_draw_edges(
        em->bm, edge_offset, edge_type, BEAMNG_EDGE_SEMANTIC_BEAM, beam_color, pos);
  }
  immUnbindProgram();

  format = immVertexFormat();
  pos = GPU_vertformat_attr_add(format, "pos", GPU_COMP_F32, 3, GPU_FETCH_FLOAT);
  immBindBuiltinProgram(GPU_SHADER_3D_POINT_UNIFORM_SIZE_UNIFORM_COLOR_AA);
  immUniform1f("size", 6.5f);
  const float owned_color[4] = {0.15f, 0.55f, 1.0f, 1.0f};
  beamng_overlay_draw_points(em->bm, proxy_offset, proxy_type, false, owned_color, pos);
  immUniform1f("size", 8.0f);
  const float proxy_color[4] = {1.0f, 0.62f, 0.05f, 1.0f};
  beamng_overlay_draw_points(em->bm, proxy_offset, proxy_type, true, proxy_color, pos);
  immUnbindProgram();

  format = immVertexFormat();
  pos = GPU_vertformat_attr_add(format, "pos", GPU_COMP_F32, 3, GPU_FETCH_FLOAT);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  GPU_line_width(2.0f);
  beamng_overlay_draw_proxy_crosses(em->bm, proxy_offset, proxy_type, proxy_color, pos);
  immUnbindProgram();

  GPU_matrix_pop();
  GPU_depth_mask(true);
  GPU_line_width(1.0f);
  GPU_blend(GPU_BLEND_NONE);
}

void OVERLAY_edit_mesh_init(OVERLAY_Data *vedata)
{
  OVERLAY_PrivateData *pd = vedata->stl->pd;
  const DRWContextState *draw_ctx = DRW_context_state_get();

  pd->edit_mesh.do_zbufclip = XRAY_FLAG_ENABLED(draw_ctx->v3d);

  /* Create view with depth offset */
  DRWView *default_view = (DRWView *)DRW_view_default_get();
  pd->view_edit_faces = default_view;
  pd->view_edit_faces_cage = DRW_view_create_with_zoffset(default_view, draw_ctx->rv3d, 0.5f);
  pd->view_edit_edges = DRW_view_create_with_zoffset(default_view, draw_ctx->rv3d, 1.0f);
  pd->view_edit_verts = DRW_view_create_with_zoffset(default_view, draw_ctx->rv3d, 1.5f);
}

void OVERLAY_edit_mesh_cache_init(OVERLAY_Data *vedata)
{
  using namespace blender::draw;
  g_beamng_semantic_overlay_objects.clear();
  OVERLAY_TextureList *txl = vedata->txl;
  OVERLAY_PassList *psl = vedata->psl;
  OVERLAY_PrivateData *pd = vedata->stl->pd;
  OVERLAY_ShadingData *shdata = &pd->shdata;
  DRWShadingGroup *grp = nullptr;
  GPUShader *sh = nullptr;
  DRWState state = DRWState(0);

  DefaultTextureList *dtxl = DRW_viewport_texture_list_get();

  const DRWContextState *draw_ctx = DRW_context_state_get();
  const View3DShading *shading = &draw_ctx->v3d->shading;
  ToolSettings *tsettings = draw_ctx->scene->toolsettings;
  View3D *v3d = draw_ctx->v3d;
  bool select_vert = pd->edit_mesh.select_vert = (tsettings->selectmode & SCE_SELECT_VERTEX) != 0;
  bool select_face = pd->edit_mesh.select_face = (tsettings->selectmode & SCE_SELECT_FACE) != 0;
  bool select_edge = pd->edit_mesh.select_edge = (tsettings->selectmode & SCE_SELECT_EDGE) != 0;

  bool show_face_dots = (v3d->overlay.edit_flag & V3D_OVERLAY_EDIT_FACE_DOT) != 0 ||
                        pd->edit_mesh.do_zbufclip;

  bool show_retopology = RETOPOLOGY_ENABLED(v3d);
  float retopology_offset = RETOPOLOGY_OFFSET(v3d);

  pd->edit_mesh.do_faces = true;

  int *mask = shdata->data_mask;
  mask[0] = 0xFF; /* Face Flag */
  mask[1] = 0xFF; /* Edge Flag */

  const int flag = pd->edit_mesh.flag = v3d->overlay.edit_flag;

  SET_FLAG_FROM_TEST(mask[0], flag & V3D_OVERLAY_EDIT_FACES, VFLAG_FACE_SELECTED);
  SET_FLAG_FROM_TEST(mask[0], flag & V3D_OVERLAY_EDIT_FREESTYLE_FACE, VFLAG_FACE_FREESTYLE);
  SET_FLAG_FROM_TEST(mask[1], flag & V3D_OVERLAY_EDIT_FREESTYLE_EDGE, VFLAG_EDGE_FREESTYLE);
  SET_FLAG_FROM_TEST(mask[1], flag & V3D_OVERLAY_EDIT_SEAMS, VFLAG_EDGE_SEAM);
  SET_FLAG_FROM_TEST(mask[1], flag & V3D_OVERLAY_EDIT_SHARP, VFLAG_EDGE_SHARP);
  SET_FLAG_FROM_TEST(mask[2], flag & V3D_OVERLAY_EDIT_CREASES, 0xFF);
  SET_FLAG_FROM_TEST(mask[3], flag & V3D_OVERLAY_EDIT_BWEIGHTS, 0xFF);

  if ((flag & V3D_OVERLAY_EDIT_FACES) == 0) {
    pd->edit_mesh.do_faces = false;
  }

  const bool is_wire_shmode = (shading->type == OB_WIRE);

  float backwire_opacity = (pd->edit_mesh.do_zbufclip) ? 0.5f : 1.0f;
  float face_alpha = (!pd->edit_mesh.do_faces) ? 0.0f : 1.0f;
  GPUTexture **depth_tex = (pd->edit_mesh.do_zbufclip) ? &dtxl->depth : &txl->dummy_depth_tx;

  /* Run Twice for in-front passes. */
  for (int i = 0; i < 2; i++) {
    /* Complementary Depth Pass */
    state = DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS_EQUAL | DRW_STATE_CULL_BACK;
    if (show_retopology) {
      /* Do not cull back-faces for retopology depth pass.
       * This prevents edit overlays from appearing behind any faces.
       * Doing so reduces visual clutter. */
      state &= ~DRW_STATE_CULL_BACK;
    }
    DRW_PASS_CREATE(psl->edit_mesh_depth_ps[i], state | pd->clipping_state);

    sh = OVERLAY_shader_edit_mesh_depth();
    grp = pd->edit_mesh_depth_grp[i] = DRW_shgroup_create(sh, psl->edit_mesh_depth_ps[i]);
    DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);
  }
  {
    /* Normals */
    state = DRW_STATE_WRITE_DEPTH | DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_LESS_EQUAL |
            (pd->edit_mesh.do_zbufclip ? DRW_STATE_BLEND_ALPHA : DRWState(0));
    DRW_PASS_CREATE(psl->edit_mesh_normals_ps, state | pd->clipping_state);

    sh = OVERLAY_shader_edit_mesh_normal();
    pd->edit_mesh_normals_grp = grp = DRW_shgroup_create(sh, psl->edit_mesh_normals_ps);
    DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
    DRW_shgroup_uniform_float_copy(grp, "normalSize", v3d->overlay.normals_length);
    DRW_shgroup_uniform_float_copy(grp, "alpha", backwire_opacity);
    DRW_shgroup_uniform_texture_ref(grp, "depthTex", depth_tex);
    DRW_shgroup_uniform_bool_copy(grp,
                                  "isConstantScreenSizeNormals",
                                  (flag & V3D_OVERLAY_EDIT_CONSTANT_SCREEN_SIZE_NORMALS) != 0);
    DRW_shgroup_uniform_float_copy(
        grp, "normalScreenSize", v3d->overlay.normals_constant_screen_size);
    DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);
  }
  {
    /* Mesh Analysis Pass */
    state = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_LESS_EQUAL | DRW_STATE_BLEND_ALPHA;
    DRW_PASS_CREATE(psl->edit_mesh_analysis_ps, state | pd->clipping_state);

    sh = OVERLAY_shader_edit_mesh_analysis();
    pd->edit_mesh_analysis_grp = grp = DRW_shgroup_create(sh, psl->edit_mesh_analysis_ps);
    DRW_shgroup_uniform_texture(grp, "weightTex", G_draw.weight_ramp);
  }
  /* Run Twice for in-front passes. */
  for (int i = 0; i < 2; i++) {
    GPUShader *edge_sh = OVERLAY_shader_edit_mesh_edge(!select_vert);
    GPUShader *face_sh = OVERLAY_shader_edit_mesh_face();
    const bool do_zbufclip = (i == 0 && pd->edit_mesh.do_zbufclip);
    const bool do_smooth_wire = (U.gpu_flag & USER_GPU_FLAG_NO_EDIT_MODE_SMOOTH_WIRE) == 0;
    DRWState state_common = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_LESS_EQUAL |
                            DRW_STATE_BLEND_ALPHA;
    /* Faces */
    /* Cage geom needs an offset applied to avoid Z-fighting. */
    for (int j = 0; j < 2; j++) {
      DRWPass **edit_face_ps = (j == 0) ? &psl->edit_mesh_faces_ps[i] :
                                          &psl->edit_mesh_faces_cage_ps[i];
      DRWShadingGroup **shgrp = (j == 0) ? &pd->edit_mesh_faces_grp[i] :
                                           &pd->edit_mesh_faces_cage_grp[i];
      state = state_common;
      if (show_retopology) {
        /* Cull back-faces for retopology face pass.
         * This makes it so back-faces are not drawn.
         * Doing so lets us distinguish back-faces from front-faces. */
        state |= DRW_STATE_CULL_BACK;
      }
      DRW_PASS_CREATE(*edit_face_ps, state | pd->clipping_state);

      grp = *shgrp = DRW_shgroup_create(face_sh, *edit_face_ps);
      DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
      DRW_shgroup_uniform_ivec4(grp, "dataMask", mask, 1);
      DRW_shgroup_uniform_float_copy(grp, "alpha", face_alpha);
      DRW_shgroup_uniform_bool_copy(grp, "selectFace", select_face);
      DRW_shgroup_uniform_bool_copy(grp, "wireShading", is_wire_shmode);
      DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);
    }

    if (do_zbufclip) {
      state_common |= DRW_STATE_WRITE_DEPTH;
      // state_common &= ~DRW_STATE_BLEND_ALPHA;
    }

    /* Edges */
    /* Change first vertex convention to match blender loop structure. */
    state = state_common | DRW_STATE_FIRST_VERTEX_CONVENTION;
    DRW_PASS_CREATE(psl->edit_mesh_edges_ps[i], state | pd->clipping_state);

    grp = pd->edit_mesh_edges_grp[i] = DRW_shgroup_create(edge_sh, psl->edit_mesh_edges_ps[i]);
    DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
    DRW_shgroup_uniform_ivec4(grp, "dataMask", mask, 1);
    DRW_shgroup_uniform_float_copy(grp, "alpha", backwire_opacity);
    DRW_shgroup_uniform_texture_ref(grp, "depthTex", depth_tex);
    DRW_shgroup_uniform_bool_copy(grp, "selectEdge", select_edge);
    DRW_shgroup_uniform_bool_copy(grp, "do_smooth_wire", do_smooth_wire);
    DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);

    /* Verts */
    state |= DRW_STATE_WRITE_DEPTH;
    DRW_PASS_CREATE(psl->edit_mesh_verts_ps[i], state | pd->clipping_state);
    int vert_mask[4] = {0xFF, 0xFF, 0xFF, 0xFF};

    if (select_vert) {
      sh = OVERLAY_shader_edit_mesh_vert();
      grp = pd->edit_mesh_verts_grp[i] = DRW_shgroup_create(sh, psl->edit_mesh_verts_ps[i]);
      DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
      DRW_shgroup_uniform_float_copy(grp, "alpha", backwire_opacity);
      DRW_shgroup_uniform_texture_ref(grp, "depthTex", depth_tex);
      DRW_shgroup_uniform_ivec4_copy(grp, "dataMask", vert_mask);
      DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);

      sh = OVERLAY_shader_edit_mesh_skin_root();
      grp = pd->edit_mesh_skin_roots_grp[i] = DRW_shgroup_create(sh, psl->edit_mesh_verts_ps[i]);
      DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
      DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);
    }
    /* Face-dots */
    if (select_face && show_face_dots) {
      sh = OVERLAY_shader_edit_mesh_facedot();
      grp = pd->edit_mesh_facedots_grp[i] = DRW_shgroup_create(sh, psl->edit_mesh_verts_ps[i]);
      DRW_shgroup_uniform_block(grp, "globalsBlock", G_draw.block_ubo);
      DRW_shgroup_uniform_float_copy(grp, "alpha", backwire_opacity);
      DRW_shgroup_uniform_texture_ref(grp, "depthTex", depth_tex);
      DRW_shgroup_uniform_ivec4_copy(grp, "dataMask", vert_mask);
      DRW_shgroup_uniform_float_copy(grp, "retopologyOffset", retopology_offset);
      DRW_shgroup_state_enable(grp, DRW_STATE_WRITE_DEPTH);
    }
    else {
      pd->edit_mesh_facedots_grp[i] = nullptr;
    }
  }
}

static void overlay_edit_mesh_add_ob_to_pass(OVERLAY_PrivateData *pd, Object *ob, bool in_front)
{
  using namespace blender::draw;
  blender::gpu::Batch *geom_tris, *geom_verts, *geom_edges, *geom_fcenter, *skin_roots, *circle;
  DRWShadingGroup *vert_shgrp, *edge_shgrp, *fdot_shgrp, *face_shgrp, *skin_roots_shgrp;

  bool has_edit_mesh_cage = false;
  bool has_skin_roots = false;
  /* TODO: Should be its own function. */
  Mesh &mesh = *(Mesh *)ob->data;
  if (BMEditMesh *em = mesh.runtime->edit_mesh.get()) {
    const Mesh *editmesh_eval_final = BKE_object_get_editmesh_eval_final(ob);
    const Mesh *editmesh_eval_cage = BKE_object_get_editmesh_eval_cage(ob);

    has_edit_mesh_cage = editmesh_eval_cage && (editmesh_eval_cage != editmesh_eval_final);
    has_skin_roots = CustomData_get_offset(&em->bm->vdata, CD_MVERT_SKIN) != -1;
  }

  vert_shgrp = pd->edit_mesh_verts_grp[in_front];
  edge_shgrp = pd->edit_mesh_edges_grp[in_front];
  fdot_shgrp = pd->edit_mesh_facedots_grp[in_front];
  face_shgrp = (has_edit_mesh_cage) ? pd->edit_mesh_faces_cage_grp[in_front] :
                                      pd->edit_mesh_faces_grp[in_front];
  skin_roots_shgrp = pd->edit_mesh_skin_roots_grp[in_front];

  geom_edges = DRW_mesh_batch_cache_get_edit_edges(mesh);
  geom_tris = DRW_mesh_batch_cache_get_edit_triangles(mesh);
  DRW_shgroup_call_no_cull(edge_shgrp, geom_edges, ob);
  DRW_shgroup_call_no_cull(face_shgrp, geom_tris, ob);

  if (pd->edit_mesh.select_vert) {
    geom_verts = DRW_mesh_batch_cache_get_edit_vertices(mesh);
    DRW_shgroup_call_no_cull(vert_shgrp, geom_verts, ob);

    if (has_skin_roots) {
      circle = DRW_cache_circle_get();
      skin_roots = DRW_mesh_batch_cache_get_edit_skin_roots(mesh);
      DRW_shgroup_call_instances_with_attrs(skin_roots_shgrp, ob, circle, skin_roots);
    }
  }

  if (fdot_shgrp) {
    geom_fcenter = DRW_mesh_batch_cache_get_edit_facedots(mesh);
    DRW_shgroup_call_no_cull(fdot_shgrp, geom_fcenter, ob);
  }
}

void OVERLAY_edit_mesh_cache_populate(OVERLAY_Data *vedata, Object *ob)
{
  using namespace blender::draw;
  OVERLAY_PrivateData *pd = vedata->stl->pd;
  blender::gpu::Batch *geom = nullptr;

  bool draw_as_solid = (ob->dt > OB_WIRE);
  bool do_in_front = (ob->dtx & OB_DRAW_IN_FRONT) != 0;
  bool show_retopology = (pd->edit_mesh.flag & V3D_OVERLAY_EDIT_RETOPOLOGY) != 0;
  bool do_show_mesh_analysis = (pd->edit_mesh.flag & V3D_OVERLAY_EDIT_STATVIS) != 0;
  bool fnormals_do = (pd->edit_mesh.flag & V3D_OVERLAY_EDIT_FACE_NORMALS) != 0;
  bool vnormals_do = (pd->edit_mesh.flag & V3D_OVERLAY_EDIT_VERT_NORMALS) != 0;
  bool lnormals_do = (pd->edit_mesh.flag & V3D_OVERLAY_EDIT_LOOP_NORMALS) != 0;

  if (do_show_mesh_analysis && !pd->xray_enabled) {
    geom = DRW_cache_mesh_surface_mesh_analysis_get(ob);
    if (geom) {
      DRW_shgroup_call_no_cull(pd->edit_mesh_analysis_grp, geom, ob);
    }
  }

  if (show_retopology) {
    Mesh &mesh = *(Mesh *)ob->data;
    geom = DRW_mesh_batch_cache_get_edit_triangles(mesh);
    DRW_shgroup_call_no_cull(pd->edit_mesh_depth_grp[do_in_front], geom, ob);
  }
  else if (do_in_front && draw_as_solid) {
    geom = DRW_cache_mesh_surface_get(ob);
    DRW_shgroup_call_no_cull(pd->edit_mesh_depth_grp[do_in_front], geom, ob);
  }

  if (vnormals_do || lnormals_do || fnormals_do) {
    blender::gpu::Batch *normal_geom = DRW_cache_normal_arrow_get();
    Mesh &mesh = *static_cast<Mesh *>(ob->data);
    if (vnormals_do) {
      geom = DRW_mesh_batch_cache_get_edit_vert_normals(mesh);
      DRW_shgroup_call_instances_with_attrs(pd->edit_mesh_normals_grp, ob, normal_geom, geom);
    }
    if (lnormals_do) {
      geom = DRW_mesh_batch_cache_get_edit_loop_normals(mesh);
      DRW_shgroup_call_instances_with_attrs(pd->edit_mesh_normals_grp, ob, normal_geom, geom);
    }
    if (fnormals_do) {
      geom = DRW_mesh_batch_cache_get_edit_facedots(mesh);
      DRW_shgroup_call_instances_with_attrs(pd->edit_mesh_normals_grp, ob, normal_geom, geom);
    }
  }

  if (pd->edit_mesh.do_zbufclip) {
    overlay_edit_mesh_add_ob_to_pass(pd, ob, false);
  }
  else {
    overlay_edit_mesh_add_ob_to_pass(pd, ob, do_in_front);
  }

  Mesh &mesh = *static_cast<Mesh *>(ob->data);
  BMEditMesh *em = mesh.runtime->edit_mesh.get();
  if (em != nullptr && em->bm != nullptr && beamng_edit_mesh_has_semantic_attrs(em->bm))
  {
    g_beamng_semantic_overlay_objects.append(ob);
  }

  if (DRW_state_show_text() && (pd->edit_mesh.flag & OVERLAY_EDIT_TEXT)) {
    const DRWContextState *draw_ctx = DRW_context_state_get();
    DRW_text_edit_mesh_measure_stats(draw_ctx->region, draw_ctx->v3d, ob, &draw_ctx->scene->unit);
  }
}

static void overlay_edit_mesh_draw_components(OVERLAY_PassList *psl,
                                              OVERLAY_PrivateData *pd,
                                              bool in_front)
{
  DRW_view_set_active(pd->view_edit_faces);
  DRW_draw_pass(psl->edit_mesh_faces_ps[in_front]);

  DRW_view_set_active(pd->view_edit_faces_cage);
  DRW_draw_pass(psl->edit_mesh_faces_cage_ps[in_front]);

  DRW_view_set_active(pd->view_edit_edges);
  DRW_draw_pass(psl->edit_mesh_edges_ps[in_front]);

  DRW_view_set_active(pd->view_edit_verts);
  DRW_draw_pass(psl->edit_mesh_verts_ps[in_front]);
}

void OVERLAY_edit_mesh_draw(OVERLAY_Data *vedata)
{
  OVERLAY_PassList *psl = vedata->psl;
  OVERLAY_PrivateData *pd = vedata->stl->pd;
  OVERLAY_FramebufferList *fbl = vedata->fbl;

  if (DRW_state_is_fbo()) {
    GPU_framebuffer_bind(fbl->overlay_default_fb);
  }

  DRW_draw_pass(psl->edit_mesh_analysis_ps);

  DRW_draw_pass(psl->edit_mesh_depth_ps[NOT_IN_FRONT]);

  if (pd->edit_mesh.do_zbufclip) {
    DRW_draw_pass(psl->edit_mesh_depth_ps[IN_FRONT]);

    /* Render face-fill. */
    DRW_view_set_active(pd->view_edit_faces);
    DRW_draw_pass(psl->edit_mesh_faces_ps[NOT_IN_FRONT]);

    DRW_view_set_active(pd->view_edit_faces_cage);
    DRW_draw_pass(psl->edit_mesh_faces_cage_ps[NOT_IN_FRONT]);

    DRW_view_set_active(nullptr);

    GPU_framebuffer_bind(fbl->overlay_in_front_fb);
    GPU_framebuffer_clear_depth(fbl->overlay_in_front_fb, 1.0f);
    DRW_draw_pass(psl->edit_mesh_normals_ps);

    DRW_view_set_active(pd->view_edit_edges);
    DRW_draw_pass(psl->edit_mesh_edges_ps[NOT_IN_FRONT]);

    DRW_view_set_active(pd->view_edit_verts);
    DRW_draw_pass(psl->edit_mesh_verts_ps[NOT_IN_FRONT]);
  }
  else {
    DRW_draw_pass(psl->edit_mesh_normals_ps);
    overlay_edit_mesh_draw_components(psl, pd, false);

    if (DRW_state_is_fbo()) {
      GPU_framebuffer_bind(fbl->overlay_in_front_fb);
    }

    if (!DRW_pass_is_empty(psl->edit_mesh_depth_ps[IN_FRONT])) {
      DRW_view_set_active(nullptr);
      DRW_draw_pass(psl->edit_mesh_depth_ps[IN_FRONT]);
    }

    overlay_edit_mesh_draw_components(psl, pd, true);
  }

  for (Object *ob : g_beamng_semantic_overlay_objects) {
    if (ob != nullptr) {
      beamng_overlay_draw_semantic_edit_mesh(ob);
    }
  }
}
