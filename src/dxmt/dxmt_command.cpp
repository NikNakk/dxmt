#include "dxmt_command.hpp"
#include "Metal.hpp"
#include "dxmt_context.hpp"
#include "dxmt_format.hpp"

#include "dxmt_command.h"

#define CREATE_PIPELINE(name)                                                                                          \
  auto name##_function = library.newFunction(#name);           \
  name##_pipeline = device.newComputePipelineState(name##_function, error);

namespace dxmt {

InternalCommandLibrary::InternalCommandLibrary(WMT::Device device) {
  WMT::Reference<WMT::Error> error;
  library_ = device.newLibrary(dxmt_command, dxmt_command_len, error);

  if (error) {
    ERR("Failed to create internal command library: ", error.description().getUTF8String());
    abort();
  }
};

EmulatedCommandContext::EmulatedCommandContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx): ctx(ctx) {
  auto pool = WMT::MakeAutoreleasePool();

  auto library = lib.getLibrary();

  WMT::Reference<WMT::Error> error;

  CREATE_PIPELINE(clear_texture_1d_uint);
  CREATE_PIPELINE(clear_texture_1d_array_uint);
  CREATE_PIPELINE(clear_texture_2d_uint);
  CREATE_PIPELINE(clear_texture_2d_array_uint);
  CREATE_PIPELINE(clear_texture_3d_uint);
  CREATE_PIPELINE(clear_texture_buffer_uint);
  CREATE_PIPELINE(clear_buffer_uint);
  CREATE_PIPELINE(clear_texture_1d_float);
  CREATE_PIPELINE(clear_texture_1d_array_float);
  CREATE_PIPELINE(clear_texture_2d_float);
  CREATE_PIPELINE(clear_texture_2d_array_float);
  CREATE_PIPELINE(clear_texture_3d_float);
  CREATE_PIPELINE(clear_texture_buffer_float);


  auto gs_draw_arguments_marshal_vs = library.newFunction("gs_draw_arguments_marshal");
  {
    WMTRenderPipelineInfo gs_marshal_pipeline;
    WMT::InitializeRenderPipelineInfo(gs_marshal_pipeline);
    gs_marshal_pipeline.vertex_function = gs_draw_arguments_marshal_vs;
    gs_marshal_pipeline.rasterization_enabled = false;
    gs_draw_arguments_marshal = device.newRenderPipelineState(gs_marshal_pipeline, error);
  }

  auto ts_draw_arguments_marshal_vs = library.newFunction("ts_draw_arguments_marshal");
  {
    WMTRenderPipelineInfo ts_marshal_pipeline;
    WMT::InitializeRenderPipelineInfo(ts_marshal_pipeline);
    ts_marshal_pipeline.vertex_function = ts_draw_arguments_marshal_vs;
    ts_marshal_pipeline.rasterization_enabled = false;
    ts_draw_arguments_marshal = device.newRenderPipelineState(ts_marshal_pipeline, error);
  }
}

void
EmulatedCommandContext::setComputePipelineState(WMT::ComputePipelineState state, const WMTSize &threadgroup_size) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setpso>();
  cmd.type = WMTComputeCommandSetPSO;
  cmd.pso = state;
  cmd.threadgroup_size = threadgroup_size;
}

void EmulatedCommandContext::dispatchThreads(const WMTSize &grid_size) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_dispatch>();
  cmd.type = WMTComputeCommandDispatchThreads;
  cmd.size = grid_size;
}

void
EmulatedCommandContext::setComputeBuffer(WMT::Buffer buffer, uint64_t offset, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  cmd.type = WMTComputeCommandSetBuffer;
  cmd.buffer = buffer;
  cmd.offset = offset;
  cmd.index = index;
}

void
EmulatedCommandContext::setComputeTexture(WMT::Texture texture, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  cmd.type = WMTComputeCommandSetTexture;
  cmd.texture = texture;
  cmd.index = index;
}

void
EmulatedCommandContext::setComputeBytes(const void *buf, uint64_t length, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setbytes>();
  cmd.type = WMTComputeCommandSetBytes;
  void *temp = ctx.allocate_cpu_heap(length, 8);
  memcpy(temp, buf, length);
  cmd.bytes.set(temp);
  cmd.length = length;
  cmd.index = index;
}

DepthStencilBlitContext::DepthStencilBlitContext(
    WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx
) :
    ctx_(ctx),
    device_(device) {
  WMT::Reference<WMT::Error> err;

  auto library = lib.getLibrary();

  auto vs_copy = library.newFunction("vs_present_quad");
  auto fs_copy_d24s8 = library.newFunction("fs_copy_from_buffer_d24s8");
  auto fs_copy_d32s8 = library.newFunction("fs_copy_from_buffer_d32s8");
  auto cs_copy_d24s8 = library.newFunction("cs_copy_to_buffer_d24s8");
  auto cs_copy_d32s8 = library.newFunction("cs_copy_to_buffer_d32s8");

  WMTRenderPipelineInfo pipeline_info;
  WMT::InitializeRenderPipelineInfo(pipeline_info);
  pipeline_info.vertex_function = vs_copy;
  pipeline_info.depth_pixel_format = WMTPixelFormatDepth32Float_Stencil8;
  pipeline_info.stencil_pixel_format = WMTPixelFormatDepth32Float_Stencil8;
  pipeline_info.rasterization_enabled = true;
  pipeline_info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;

  pipeline_info.fragment_function = fs_copy_d24s8;
  pso_copy_d24s8_ = device_.newRenderPipelineState(pipeline_info, err);

  pipeline_info.fragment_function = fs_copy_d32s8;
  pso_copy_d32s8_ = device_.newRenderPipelineState(pipeline_info, err);

  WMTDepthStencilInfo ds_info;
  ds_info.front_stencil.enabled = true;
  ds_info.front_stencil.stencil_compare_function = WMTCompareFunctionAlways;
  ds_info.front_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
  ds_info.front_stencil.depth_fail_op = WMTStencilOperationReplace;
  ds_info.front_stencil.stencil_fail_op = WMTStencilOperationReplace;
  ds_info.front_stencil.write_mask = 0xFF;
  ds_info.front_stencil.read_mask = 0;
  ds_info.back_stencil.enabled = true;
  ds_info.back_stencil.stencil_compare_function = WMTCompareFunctionAlways;
  ds_info.back_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
  ds_info.back_stencil.depth_fail_op = WMTStencilOperationReplace;
  ds_info.back_stencil.stencil_fail_op = WMTStencilOperationReplace;
  ds_info.back_stencil.write_mask = 0xFF;
  ds_info.back_stencil.read_mask = 0;
  ds_info.depth_compare_function = WMTCompareFunctionAlways;
  ds_info.depth_write_enabled = true;

  depth_stencil_state_ = device.newDepthStencilState(ds_info);

  pso_copy_to_buffer_d24s8_ = device_.newComputePipelineState(cs_copy_d24s8, err);
  pso_copy_to_buffer_d32s8_ = device_.newComputePipelineState(cs_copy_d32s8, err);
}

RateMapUnwarpContext::RateMapUnwarpContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx) :
    ctx_(ctx),
    device_(device) {
  auto library = lib.getLibrary();
  vs_ = library.newFunction("vs_present_quad");
  fs_ = library.newFunction("fs_rate_map_unwarp");
  fs_relayout_ = library.newFunction("fs_rate_map_relayout");
}

WMT::RenderPipelineState
RateMapUnwarpContext::pipeline(
    WMT::Reference<WMT::Function> &fs, std::unordered_map<uint32_t, WMT::Reference<WMT::RenderPipelineState>> &cache,
    WMTPixelFormat format
) {
  if (!cache.contains(format)) {
    WMT::Reference<WMT::Error> err;
    WMTRenderPipelineInfo pipeline_info;
    WMT::InitializeRenderPipelineInfo(pipeline_info);
    pipeline_info.vertex_function = vs_;
    pipeline_info.fragment_function = fs;
    pipeline_info.colors[0].pixel_format = format;
    pipeline_info.rasterization_enabled = true;
    pipeline_info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
    cache.emplace(format, device_.newRenderPipelineState(pipeline_info, err));
  }
  return cache.at(format);
}

struct rate_map_relayout_desc {
  uint32_t has_source_layout;
};

bool
RateMapUnwarpContext::relayout(const Rc<Texture> &target, const WMT::Reference<WMT::Buffer> &tables) {
  auto format = target->pixelFormat();
  if (!fs_relayout_ || !tables || target->sampleCount() != 1 || target->miplevelCount() != 1 ||
      target->arrayLength() != 1 || target->textureType() != WMTTextureType2D || !supports(format) ||
      !(target->usage() & WMTTextureUsageRenderTarget)) {
    static bool logged;
    if (!std::exchange(logged, true))
      WARN("Rate-map relayout refused: function=", unsigned(bool(fs_relayout_)), " samples=", target->sampleCount(),
           " levels=", target->miplevelCount(), " layers=", target->arrayLength(), " format=", unsigned(format));
    return false;
  }
  WMT::RenderPipelineState pso = pipeline(fs_relayout_, relayout_pso_cache_, format);
  if (!pso)
    return false;
  auto width = target->width(), height = target->height();
  if (!relayout_scratch_ || relayout_scratch_->width() != width || relayout_scratch_->height() != height ||
      relayout_scratch_->pixelFormat() != format) {
    WMTTextureInfo desc = {};
    desc.width = width; desc.height = height; desc.depth = 1; desc.array_length = 1;
    desc.type = WMTTextureType2D; desc.pixel_format = format; desc.mipmap_level_count = 1; desc.sample_count = 1;
    desc.usage = WMTTextureUsage(WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead);
    desc.options = WMTResourceStorageModePrivate;
    Rc<Texture> scratch = new Texture(desc, device_);
    auto allocation = scratch->allocate(TextureAllocationFlag::GpuPrivate);
    if (!allocation || !allocation->texture())
      return false;
    scratch->rename(std::move(allocation));
    relayout_scratch_ = std::move(scratch);
  }
  // The target's texels as they are, then drawn back in the new layout.
  ctx_.startBlitPass();
  auto &copy = ctx_.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
  copy.type = WMTBlitCommandCopyFromTextureToTexture;
  copy.src = ctx_.access(target, 0, 0, ResourceAccess::Read);
  copy.src_slice = 0; copy.src_level = 0; copy.src_origin = {0, 0, 0}; copy.src_size = {width, height, 1};
  copy.dst = ctx_.access(relayout_scratch_, 0, 0, ResourceAccess::Write);
  copy.dst_slice = 0; copy.dst_level = 0; copy.dst_origin = {0, 0, 0};
  ctx_.endPass();

  TextureViewDescriptor view_desc;
  view_desc.type = WMTTextureType2D;
  view_desc.format = format;
  view_desc.firstMiplevel = 0;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = 0;
  view_desc.arraySize = 1;
  auto target_view = target->createView(view_desc);
  auto scratch_view = relayout_scratch_->createView(view_desc);
  auto &pass_info = *ctx_.startRenderPass(0, 0, 1, 0);
  pass_info.rasterization_rate_map = {};
  pass_info.rate_map_excluded = true;
  // References keep both tables alive until the pass is encoded.
  pass_info.rate_map_positions = target->rate_map_layout;
  pass_info.rate_map_read = tables;
  auto &color = pass_info.colors[0];
  color.attachment = ctx_.access<PipelineStage::Pixel>(target, target_view, ResourceAccess::Write);
  color.depth_plane = 0;
  color.load_action = WMTLoadActionDontCare;
  color.store_action = WMTStoreActionStore;
  pass_info.tile_barrier_pso_key.color_formats[0] = format;
  pass_info.render_target_width = width;
  pass_info.render_target_height = height;
  pass_info.render_target_array_length = 0;
  pass_info.default_raster_sample_count = 1;
  auto source = ctx_.access<PipelineStage::Pixel>(relayout_scratch_, scratch_view, ResourceAccess::Read).texture;

  auto &setpso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
  setpso.type = WMTRenderCommandSetPSO;
  setpso.pso = pso;
  auto &setvp = ctx_.encodeRenderCommand<wmtcmd_render_setviewport>();
  setvp.type = WMTRenderCommandSetViewport;
  setvp.viewport = {0.0, 0.0, (double)width, (double)height, 0.0, 1.0};
  auto &setscissor = ctx_.encodeRenderCommand<wmtcmd_render_setscissorrect>();
  setscissor.type = WMTRenderCommandSetScissorRect;
  setscissor.scissor_rect = {0, 0, width, height};
  auto &settex = ctx_.encodeRenderCommand<wmtcmd_render_settexture>();
  settex.type = WMTRenderCommandSetFragmentTexture;
  settex.texture = source;
  settex.index = 0;
  auto bind = [&](WMT::Buffer buffer, unsigned index) {
    auto &setbuf = ctx_.encodeRenderCommand<wmtcmd_render_setbuffer>();
    setbuf.type = WMTRenderCommandSetFragmentBuffer;
    setbuf.buffer = buffer.handle;
    setbuf.index = index;
    setbuf.offset = 0;
  };
  const bool has_source = bool(target->rate_map_layout);
  bind(has_source ? WMT::Buffer(target->rate_map_layout) : WMT::Buffer(tables), kCustomBufferArgumentIndex0);
  bind(WMT::Buffer(tables), kCustomBufferArgumentIndex2);
  rate_map_relayout_desc desc{has_source ? 1u : 0u};
  auto &setdesc = ctx_.encodeRenderCommand<wmtcmd_render_setbytes>();
  setdesc.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx_.allocate_cpu_heap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = kCustomBufferArgumentIndex1;
  auto &draw = ctx_.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = WMTPrimitiveTypeTriangle;
  draw.vertex_start = 0;
  draw.vertex_count = 3;
  draw.base_instance = 0;
  draw.instance_count = 1;
  ctx_.endPass();
  target->rate_map_layout = tables;
  return true;
}

bool
RateMapUnwarpContext::supports(WMTPixelFormat format) {
  switch (Forget_sRGB(format)) {
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatRGB10A2Unorm:
  case WMTPixelFormatRGBA16Float:
  case WMTPixelFormatRG11B10Float:
  // Any filterable, non-integer colour format: the shader samples and writes float4.
  case WMTPixelFormatBGR10A2Unorm:
  case WMTPixelFormatRGBA16Unorm:
  case WMTPixelFormatRGBA32Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRG16Unorm:
  case WMTPixelFormatR16Float:
  case WMTPixelFormatR16Unorm:
  case WMTPixelFormatRG8Unorm:
  case WMTPixelFormatR8Unorm:
    return true;
  default:
    return false;
  }
}

struct rate_map_readback_desc {
  uint32_t has_tables;
};

struct rate_map_unwarp_desc {
  float src_origin[2];
  float dst_origin[2];
  uint32_t swap_red_blue;
};

// A plain copy between these formats is a bitcast (d3d11_context_impl.cpp), which a
// resampling copy matches by swapping red and blue.
static bool
RedBlueSwapped(WMTPixelFormat a, WMTPixelFormat b) {
  a = Forget_sRGB(a);
  b = Forget_sRGB(b);
  return (a == WMTPixelFormatBGRA8Unorm && b == WMTPixelFormatRGBA8Unorm) ||
         (a == WMTPixelFormatRGBA8Unorm && b == WMTPixelFormatBGRA8Unorm) ||
         (a == WMTPixelFormatBGR10A2Unorm && b == WMTPixelFormatRGB10A2Unorm) ||
         (a == WMTPixelFormatRGB10A2Unorm && b == WMTPixelFormatBGR10A2Unorm);
}

bool
RateMapUnwarpContext::copy(
    const Rc<Texture> &src, uint32_t src_level, uint32_t src_slice, WMTOrigin src_origin, WMTSize size,
    const Rc<Texture> &dst, uint32_t dst_level, uint32_t dst_slice, WMTOrigin dst_origin
) {
  auto format = dst->pixelFormat();
  const bool swap = RedBlueSwapped(src->pixelFormat(), format);
  if (!fs_ || !src->rate_map_layout || src->sampleCount() != 1 || dst->sampleCount() != 1 || src_level || !supports(format) ||
      (Forget_sRGB(src->pixelFormat()) != Forget_sRGB(format) && !swap)) {
    static bool logged;
    if (!std::exchange(logged, true))
      WARN("Rate-map copy refused: function=", unsigned(bool(fs_)), " samples=", src->sampleCount(), "/", dst->sampleCount(),
           " level=", src_level, " formats=", unsigned(src->pixelFormat()), "/", unsigned(format));
    return false;
  }
  if (!pso_cache_.contains(format)) {
    WMT::Reference<WMT::Error> err;
    WMTRenderPipelineInfo pipeline_info;
    WMT::InitializeRenderPipelineInfo(pipeline_info);
    pipeline_info.vertex_function = vs_;
    pipeline_info.fragment_function = fs_;
    pipeline_info.colors[0].pixel_format = format;
    pipeline_info.rasterization_enabled = true;
    pipeline_info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
    pso_cache_.emplace(format, device_.newRenderPipelineState(pipeline_info, err));
  }
  WMT::RenderPipelineState pso = pso_cache_.at(format);
  if (!pso) {
    static bool logged;
    if (!std::exchange(logged, true))
      WARN("Rate-map copy refused: no pipeline for format ", unsigned(format));
    return false;
  }

  // Both views take the destination's sRGB-ness, so bytes are preserved across an sRGB pair;
  // the source keeps its own format family, which needs no MTLTextureUsagePixelFormatView.
  TextureViewDescriptor view_desc;
  view_desc.type = WMTTextureType2D;
  view_desc.format = !swap ? format
                     : Is_sRGBVariant(format) ? Recall_sRGB(Forget_sRGB(src->pixelFormat()))
                                              : Forget_sRGB(src->pixelFormat());
  view_desc.firstMiplevel = 0;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = src_slice;
  view_desc.arraySize = 1;
  auto src_view = src->createView(view_desc);
  view_desc.format = format;
  view_desc.firstMiplevel = dst_level;
  view_desc.firstArraySlice = dst_slice;
  auto dst_view = dst->createView(view_desc);

  auto &pass_info = *ctx_.startRenderPass(0, 0, 1, 0);
  // Never a mapped pass; the reference keeps the layout tables alive until it is encoded.
  pass_info.rasterization_rate_map = {};
  pass_info.rate_map_excluded = true;
  pass_info.rate_map_positions = src->rate_map_layout;
  auto &color = pass_info.colors[0];
  color.attachment = ctx_.access<PipelineStage::Pixel>(dst, dst_view, ResourceAccess::Write);
  color.depth_plane = 0;
  color.load_action = WMTLoadActionLoad;
  color.store_action = WMTStoreActionStore;
  pass_info.tile_barrier_pso_key.color_formats[0] = format;
  auto width = dst->width(dst_view), height = dst->height(dst_view);
  pass_info.render_target_width = width;
  pass_info.render_target_height = height;
  pass_info.render_target_array_length = 0;
  pass_info.default_raster_sample_count = 1;
  auto source = ctx_.access<PipelineStage::Pixel>(src, src_view, ResourceAccess::Read).texture;

  auto &setpso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
  setpso.type = WMTRenderCommandSetPSO;
  setpso.pso = pso;

  auto &setvp = ctx_.encodeRenderCommand<wmtcmd_render_setviewport>();
  setvp.type = WMTRenderCommandSetViewport;
  setvp.viewport = {0.0, 0.0, (double)width, (double)height, 0.0, 1.0};

  auto &setscissor = ctx_.encodeRenderCommand<wmtcmd_render_setscissorrect>();
  setscissor.type = WMTRenderCommandSetScissorRect;
  setscissor.scissor_rect = {dst_origin.x, dst_origin.y, std::min<uint64_t>(size.width, width - dst_origin.x),
                             std::min<uint64_t>(size.height, height - dst_origin.y)};

  auto &settex = ctx_.encodeRenderCommand<wmtcmd_render_settexture>();
  settex.type = WMTRenderCommandSetFragmentTexture;
  settex.texture = source;
  settex.index = 0;

  auto &setbuf = ctx_.encodeRenderCommand<wmtcmd_render_setbuffer>();
  setbuf.type = WMTRenderCommandSetFragmentBuffer;
  setbuf.buffer = src->rate_map_layout.handle;
  setbuf.index = kCustomBufferArgumentIndex0;
  setbuf.offset = 0;

  rate_map_unwarp_desc desc{{float(src_origin.x), float(src_origin.y)}, {float(dst_origin.x), float(dst_origin.y)}, swap ? 1u : 0u};
  auto &setdesc = ctx_.encodeRenderCommand<wmtcmd_render_setbytes>();
  setdesc.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx_.allocate_cpu_heap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = kCustomBufferArgumentIndex1;

  auto &draw = ctx_.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = WMTPrimitiveTypeTriangle;
  draw.vertex_start = 0;
  draw.vertex_count = 3;
  draw.base_instance = 0;
  draw.instance_count = 1;

  ctx_.endPass();
  dst->rate_map_layout = {};
  return true;
}

struct linear_texture_desc {
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
};

void
DepthStencilBlitContext::copyFromBuffer(
    const Rc<Buffer> &src, uint64_t src_offset, uint64_t src_length, uint32_t bytes_per_row, uint32_t bytes_per_image,
    const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, bool from_d24s8
) {

  TextureViewDescriptor view_desc;
  switch (depth_stencil->textureType()) {
  case WMTTextureType2D:
  case WMTTextureType2DArray:
  case WMTTextureTypeCube:
  case WMTTextureTypeCubeArray:
    view_desc.type = WMTTextureType2D;
    break;
  /*
  - 1d is already mapped to 2d
  - staging texture cannot be multisampled
  */
  default:
    return;
  }
  view_desc.format = depth_stencil->pixelFormat();
  view_desc.firstMiplevel = level;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = slice;
  view_desc.arraySize = 1;

  auto view = depth_stencil->createView(view_desc);

  auto width = depth_stencil->width(view);
  auto height = depth_stencil->height(view);
  auto &pass_info = *ctx_.startRenderPass(0b11, 0, 0, 0);
  auto &depth = pass_info.depth;
  depth.attachment = ctx_.access<PipelineStage::Pixel>(depth_stencil, view, ResourceAccess::Write);
  depth.depth_plane = 0;
  depth.load_action = WMTLoadActionLoad;
  depth.store_action = WMTStoreActionStore;

  auto &stencil = pass_info.stencil;
  stencil.attachment = ctx_.access<PipelineStage::Pixel>(depth_stencil, view, ResourceAccess::Write);
  stencil.depth_plane = 0;
  stencil.load_action = WMTLoadActionLoad;
  stencil.store_action = WMTStoreActionStore;

  auto [src_, src_sub_offset] =
      ctx_.access<PipelineStage::Pixel>(src, src_offset, src_length, ResourceAccess::Read);

  pass_info.render_target_width = width;
  pass_info.render_target_height = height;
  pass_info.render_target_array_length = 0;
  pass_info.default_raster_sample_count = depth_stencil->sampleCount();

  auto &setpso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
  setpso.type = WMTRenderCommandSetPSO;
  setpso.pso = from_d24s8 ? pso_copy_d24s8_: pso_copy_d32s8_;

  auto &setvp = ctx_.encodeRenderCommand<wmtcmd_render_setviewport>();
  setvp.type = WMTRenderCommandSetViewport;
  setvp.viewport = {0.0, 0.0, (double)width, (double)height, 0.0, 1.0};

  auto &setdsso = ctx_.encodeRenderCommand<wmtcmd_render_setdsso>();
  setdsso.type = WMTRenderCommandSetDSSO;
  setdsso.dsso = depth_stencil_state_.handle;
  setdsso.stencil_ref = 0;

  auto &setbuf = ctx_.encodeRenderCommand<wmtcmd_render_setbuffer>();
  setbuf.type = WMTRenderCommandSetFragmentBuffer;
  setbuf.buffer = src_->buffer();
  setbuf.index = kCustomBufferArgumentIndex0;
  setbuf.offset = src_offset + src_sub_offset;

  linear_texture_desc desc{bytes_per_row, bytes_per_image};
  auto &setdesc = ctx_.encodeRenderCommand<wmtcmd_render_setbytes>();
  setdesc.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx_.allocate_cpu_heap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = kCustomBufferArgumentIndex1;

  auto &draw = ctx_.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = WMTPrimitiveTypeTriangle;
  draw.vertex_start = 0;
  draw.vertex_count = 3;
  draw.base_instance = 0;
  draw.instance_count = 1;

  ctx_.endPass();
}

void
DepthStencilBlitContext::copyFromTexture(
    const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, const Rc<Buffer> &dst, uint64_t dst_offset,
    uint64_t dst_length, uint32_t bytes_per_row, uint32_t bytes_per_image, bool to_d24s8
) {
  TextureViewDescriptor view_desc;
  switch (depth_stencil->textureType()) {
  case WMTTextureType2D:
  case WMTTextureType2DArray:
  case WMTTextureTypeCube:
  case WMTTextureTypeCubeArray:
    view_desc.type = WMTTextureType2D;
    break;
  /*
  - 1d is already mapped to 2d
  - staging texture cannot be multisampled
  */
  default:
    return;
  }
  view_desc.format = WMTPixelFormatDepth32Float_Stencil8;
  view_desc.firstMiplevel = level;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = slice;
  view_desc.arraySize = 1;
  auto depth_view = depth_stencil->createView(view_desc);

  view_desc.format = WMTPixelFormatX32_Stencil8;
  auto stencil_view = depth_stencil->createView(view_desc);

  ctx_.startComputePass(0);
  auto tex_depth = ctx_.access(depth_stencil, depth_view, ResourceAccess::Read).texture;
  auto tex_stencil = ctx_.access(depth_stencil, stencil_view, ResourceAccess::Read).texture;
  auto [dst_, dst_sub_offset] = ctx_.access(dst, dst_offset, dst_length, ResourceAccess::Write);

  auto &setpso = ctx_.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = to_d24s8 ? pso_copy_to_buffer_d24s8_ : pso_copy_to_buffer_d32s8_;
  setpso.threadgroup_size = {8, 4, 1};

  auto &setdepth = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setdepth.type = WMTComputeCommandSetTexture;
  setdepth.texture = tex_depth;
  setdepth.index = 0;

  auto &setstencil = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setstencil.type = WMTComputeCommandSetTexture;
  setstencil.texture = tex_stencil;
  setstencil.index = 1;

  auto &setbuf = ctx_.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = 0;
  setbuf.offset = dst_offset + dst_sub_offset;

  linear_texture_desc desc{bytes_per_row, bytes_per_image};
  auto &setdesc = ctx_.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setdesc.type = WMTComputeCommandSetBytes;
  void *temp = ctx_.allocate_cpu_heap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = 1;

  // Stay-warped foveation: the texture holds the rate map's physical layout, and the
  // readback gives the logical image, as D3D11 requires. The destination stands in for
  // the tables when there are none; the shader then never reads them.
  const bool warped = bool(depth_stencil->rate_map_layout) && !level;
  auto &settables = ctx_.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  settables.type = WMTComputeCommandSetBuffer;
  settables.buffer = warped ? WMT::Buffer(depth_stencil->rate_map_layout).handle : dst_->buffer();
  settables.index = 2;
  settables.offset = warped ? 0 : dst_offset + dst_sub_offset;

  rate_map_readback_desc map{warped ? 1u : 0u};
  auto &setmap = ctx_.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setmap.type = WMTComputeCommandSetBytes;
  void *map_temp = ctx_.allocate_cpu_heap(sizeof(map), 16);
  memcpy(map_temp, &map, sizeof(map));
  setmap.bytes.set(map_temp);
  setmap.length = sizeof(map);
  setmap.index = 3;

  auto width = depth_stencil->width(depth_view);
  auto height = depth_stencil->height(depth_view);
  auto &dispatch = ctx_.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = {width, height, 1};

  ctx_.endPass();
}

MTLFXMVScaleContext::MTLFXMVScaleContext(
    WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx
) :
    ctx_(ctx),
    device_(device) {
  WMT::Reference<WMT::Error> err;

  auto library = lib.getLibrary();

  auto cs_ = library.newFunction("cs_downscale_dilated_mv");

  pso_downscale_dilated_mv_ = device_.newComputePipelineState(cs_, err);
}

struct downscale_dilated_mv_desc {
  float scale_x;
  float scale_y;
};

void
MTLFXMVScaleContext::dispatch(
    const Rc<Texture> &dilated, TextureViewKey view_dilated, const Rc<Texture> &downscaled,
    TextureViewKey view_downscaled, float mv_scale_x, float mv_scale_y
) {
  ctx_.startComputePass(0);
  auto tex_dilated = ctx_.access(dilated, view_dilated, ResourceAccess::Read).texture;
  auto tex_downscaled = ctx_.access(downscaled, view_downscaled, ResourceAccess::Write).texture;

  auto &setpso = ctx_.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso_downscale_dilated_mv_;
  setpso.threadgroup_size = {8, 4, 1};

  auto &setdepth = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setdepth.type = WMTComputeCommandSetTexture;
  setdepth.texture = tex_dilated;
  setdepth.index = 0;

  auto &setstencil = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setstencil.type = WMTComputeCommandSetTexture;
  setstencil.texture = tex_downscaled;
  setstencil.index = 1;

  downscale_dilated_mv_desc desc{mv_scale_x, mv_scale_y};
  auto &setdesc = ctx_.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setdesc.type = WMTComputeCommandSetBytes;
  void *temp = ctx_.allocate_cpu_heap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = 0;

  auto width = downscaled->width(view_downscaled);
  auto height = downscaled->height(view_downscaled);
  auto &dispatch = ctx_.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = {width, height, 1};

  ctx_.endPass();
}

TileBarrierContext::TileBarrierContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx) :
    ctx_(ctx),
    device_(device) {
  tile_function_ = lib.getLibrary().newFunction("tile_barrier");
}

void
TileBarrierContext::dispatch() {
  if (auto tile_pso = getPSO(ctx_.currentRenderEncoder()->tile_barrier_pso_key)) {
    auto &cmd_pso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
    cmd_pso.type = WMTRenderCommandSetPSO;
    cmd_pso.pso = tile_pso;

    auto &cmd_dispatch = ctx_.encodeRenderCommand<wmtcmd_render_dispatch_threads_per_tile>();
    cmd_dispatch.type = WMTRenderCommandDispatchThreadsPerTile;
    cmd_dispatch.width = kBarrierTileSize;
    cmd_dispatch.height = kBarrierTileSize;

    if (auto pso_recover = ctx_.currentRenderEncoder()->last_pso) {
      auto &cmd_recover = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
      cmd_recover.type = WMTRenderCommandSetPSO;
      cmd_recover.pso = pso_recover;
    }
  }
}

WMT::RenderPipelineState
TileBarrierContext::getPSO(TileBarrierPSOKey &key) {
  auto it = psos_.find(key);
  if (it != psos_.end())
    return it->second;

  WMTTileRenderPipelineInfo info;
  WMT::InitializeTileRenderPipelineInfo(info);
  memcpy(&info.color_formats, key.color_formats, sizeof(key.color_formats));
  info.raster_sample_count = key.raster_sample_count;
  info.tile_function = tile_function_;

  WMT::Reference<WMT::Error> err;
  auto pso = device_.newRenderPipelineState(info, err);

  if (!pso) {
    ERR("Failed to create tile PSO: ", err.description().getUTF8String());
    return {};
  }

  return psos_.emplace(key, std::move(pso)).first->second;
}

} // namespace dxmt