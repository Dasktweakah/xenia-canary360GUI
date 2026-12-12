/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the fade to black and back around a dashboard switch.       *
 ******************************************************************************
 */

#include "xenia/app/b360_dash_fade.h"

#include <cstdint>

#include "xenia/kernel/xam/b360_dash_switch.h"

namespace xe {
namespace app {

void DashFadeDrawer::Draw(ui::UIDrawContext& context) {
  const float level = kernel::xam::b360::DashFadeLevel();
  if (level <= 0.0f || !immediate_drawer_) {
    return;
  }
  const float width = float(context.render_target_width());
  const float height = float(context.render_target_height());
  if (width <= 0.0f || height <= 0.0f) {
    return;
  }
  const uint32_t alpha = uint32_t(level * 255.0f + 0.5f);
  const uint32_t color = (alpha << 24);  // black
  const ui::ImmediateVertex vertices[4] = {
      {0.0f, 0.0f, 0.0f, 0.0f, color},
      {width, 0.0f, 1.0f, 0.0f, color},
      {0.0f, height, 0.0f, 1.0f, color},
      {width, height, 1.0f, 1.0f, color},
  };
  const uint16_t indices[6] = {0, 1, 2, 1, 3, 2};
  immediate_drawer_->Begin(context, width, height);
  ui::ImmediateDrawBatch batch;
  batch.vertices = vertices;
  batch.vertex_count = 4;
  batch.indices = indices;
  batch.index_count = 6;
  immediate_drawer_->BeginDrawBatch(batch);
  ui::ImmediateDraw draw;
  draw.primitive_type = ui::ImmediatePrimitiveType::kTriangles;
  draw.count = 6;
  draw.texture = nullptr;
  immediate_drawer_->Draw(draw);
  immediate_drawer_->EndDrawBatch();
  immediate_drawer_->End();

  // Taking over from another Xenia: this black frame is on screen now, so
  // that one may close.
  kernel::xam::b360::DashFadeFirstPaint();

  // Keep painting while the fade moves (the dashboard may not be drawing).
  if (level < 1.0f) {
    context.presenter().RequestUIPaintFromUIThread();
  }
}

}  // namespace app
}  // namespace xe
