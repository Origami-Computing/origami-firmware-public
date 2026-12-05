#include "apps/photos_policy.h"

using namespace apps::photos::policy;

// Sheet contents per item kind and cloud state.
// Upload is offered whether or not the item was uploaded before (re-upload).
static_assert(sheetFor(false).count == 3, "photo: upload + delete + exit");
static_assert(sheetFor(false).at(0) == Action::Upload, "photo defaults to Upload");
static_assert(sheetFor(false).at(1) == Action::Delete, "photo offers Delete");
static_assert(sheetFor(false).at(2) == Action::Exit, "photo Exit is last");
static_assert(sheetFor(true).count == 4, "video: play + upload + delete + exit");
static_assert(sheetFor(true).at(0) == Action::Play, "video defaults to Play");
static_assert(sheetFor(true).at(1) == Action::Upload, "video offers Upload");
static_assert(sheetFor(true).at(2) == Action::Delete, "video offers Delete");
static_assert(sheetFor(true).at(3) == Action::Exit, "video Exit is last");
static_assert(sheetFor(true).at(99) == Action::Exit, "out-of-range clamps to Exit");
static_assert(sheetFor(false).at(moveRow(1, 24, sheetFor(false).count)) == Action::Exit,
              "a burst past Delete clamps onto Exit");
static_assert(actionName(Action::Exit)[0] == 'e', "exit has a status name");

// Focus clamps; bursts never wrap.
static_assert(moveRow(0, -1, 3) == 0, "clamp at top");
static_assert(moveRow(0, 1, 3) == 1, "down one");
static_assert(moveRow(0, 24, 3) == 1, "burst moves one row");
static_assert(moveRow(2, 24, 3) == 2, "clamp at bottom");
static_assert(moveRow(1, 0, 3) == 1, "zero preserves");
static_assert(moveRow(0, 1, 1) == 0, "single row");
static_assert(moveRow(0, 1, 0) == 0, "empty sheet");

// Confirmation defaults to Cancel and needs an explicit turn to Delete.
static_assert(moveConfirm(false, 1) == true, "clockwise selects Delete");
static_assert(moveConfirm(true, -1) == false, "counter-clockwise selects Cancel");
static_assert(moveConfirm(false, 0) == false, "zero preserves Cancel");

static_assert(indexAfterRemoval(0, 159) == 0, "first selects successor");
static_assert(indexAfterRemoval(80, 159) == 80, "middle selects successor");
static_assert(indexAfterRemoval(159, 159) == 158, "last selects predecessor");
static_assert(indexAfterRemoval(0, 0) == 0, "only image leaves empty gallery");
