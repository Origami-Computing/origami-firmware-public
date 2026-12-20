#include "KappCanvas.h"
#include "kapp_game_helpers.h"
#include "config/screen_chrome_layout.h"
#include "config/tetris_layout.h"

#include <cstdio>
#include <cstring>

namespace {

constexpr int kCols = tetris_layout::kBoardCols;
constexpr int kRows = tetris_layout::kBoardRows;
constexpr int kCell = tetris_layout::kCellSize;
constexpr int kGap = tetris_layout::kCellGap;
constexpr int kBoardW = tetris_layout::kBoardW;
constexpr int kBoardH = tetris_layout::kBoardH;
constexpr int kCellW = kBoardW / kCols;
constexpr int kBoardX = tetris_layout::kBoardX;
constexpr int kBoardY = tetris_layout::kBoardY;

const uint16_t kColors[] = {
    0x0000, 0x07FF, 0x001F, 0xFD20, 0xFFE0, 0x07E0, 0xF81F, 0xF800,
};
constexpr uint16_t kBg = 0x10A2;
constexpr uint16_t kGrid = 0x18E3;
constexpr uint16_t kScreenBg = 0x0000;

struct Piece {
  int8_t cells[4][2];
};

const Piece kPieces[7][4] = {
    // I
    {{{{0, -1}, {0, 0}, {0, 1}, {0, 2}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {2, 0}}},
     {{{0, -1}, {0, 0}, {0, 1}, {0, 2}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {2, 0}}}},
    // J
    {{{{-1, -1}, {0, -1}, {0, 0}, {0, 1}}},
     {{{-1, 0}, {-1, 1}, {0, 0}, {1, 0}}},
     {{{0, -1}, {0, 0}, {0, 1}, {1, 1}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {1, -1}}}},
    // L
    {{{{0, -1}, {0, 0}, {0, 1}, {1, -1}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {-1, -1}}},
     {{{0, -1}, {0, 0}, {0, 1}, {-1, 1}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {1, 1}}}},
    // O
    {{{{0, 0}, {1, 0}, {0, 1}, {1, 1}}},
     {{{0, 0}, {1, 0}, {0, 1}, {1, 1}}},
     {{{0, 0}, {1, 0}, {0, 1}, {1, 1}}},
     {{{0, 0}, {1, 0}, {0, 1}, {1, 1}}}},
    // S
    {{{{0, 0}, {1, 0}, {-1, 1}, {0, 1}}},
     {{{0, -1}, {0, 0}, {1, 0}, {1, 1}}},
     {{{0, 0}, {1, 0}, {-1, 1}, {0, 1}}},
     {{{0, -1}, {0, 0}, {1, 0}, {1, 1}}}},
    // T
    {{{{-1, 0}, {0, 0}, {1, 0}, {0, 1}}},
     {{{0, -1}, {0, 0}, {0, 1}, {-1, 0}}},
     {{{-1, 0}, {0, 0}, {1, 0}, {0, -1}}},
     {{{0, -1}, {0, 0}, {0, 1}, {1, 0}}}},
    // Z
    {{{{-1, 0}, {0, 0}, {0, 1}, {1, 1}}},
     {{{0, 0}, {0, 1}, {1, -1}, {1, 0}}},
     {{{-1, 0}, {0, 0}, {0, 1}, {1, 1}}},
     {{{0, 0}, {0, 1}, {1, -1}, {1, 0}}}},
};

struct State {
  uint8_t board[kRows][kCols];
  int piece, rot, px, py;
  int nextPiece;
  int score, lines, level;
  uint32_t lastDropMs;
  bool gameOver;
  int rotaryAccum;
};

const KamiAppAbiV1* g_abi = nullptr;
State s{};
uint16_t g_boardTiles[kRows * kCols]{};

void playMove()     { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 600.f,  600.f,  0.025f, 0.30f, 0.05f, 0.30f); }
void playRotate()   { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 900.f,  700.f,  0.040f, 0.40f, 0.05f, 0.40f); }
void playDrop()     { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 300.f,   80.f,  0.100f, 0.50f, 0.02f, 0.50f); }
void playLock()     { kapp_sfx::playDef(g_abi, kapp_sfx::Noise,  200.f,  100.f,  0.060f, 0.35f, 0.01f, 0.60f); }
void playLine1()    { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 523.f, 1047.f,  0.150f, 0.50f, 0.02f, 0.30f); }
void playLine4()    { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 523.f,  523.f,  0.300f, 0.60f, 0.02f, 0.20f, 784.f, 1047.f); }
void playGameOver() { kapp_sfx::playDef(g_abi, kapp_sfx::Saw,    400.f,   60.f,  0.500f, 0.50f, 0.01f, 0.70f); }
void playLevelUp()  { kapp_sfx::playDef(g_abi, kapp_sfx::Square, 660.f,  660.f,  0.250f, 0.50f, 0.02f, 0.20f, 880.f, 1175.f); }

void syncBoardTiles() {
  for (int r = 0; r < kRows; r++) {
    for (int c = 0; c < kCols; c++) {
      const uint8_t val = s.board[r][c];
      g_boardTiles[r * kCols + c] = val > 0 ? kColors[val] : kBg;
    }
  }
}

int dropInterval() {
  const int speeds[] = {800, 720, 630, 550, 470, 380, 300, 220, 140, 100,
                        80, 80, 80, 70, 70, 70, 60, 60, 60, 50};
  int lvl = s.level;
  if (lvl >= 20) lvl = 19;
  return speeds[lvl];
}

bool pieceFits(int piece, int rot, int px, int py) {
  const Piece& p = kPieces[piece][rot & 3];
  for (int i = 0; i < 4; i++) {
    const int c = px + p.cells[i][0];
    const int r = py + p.cells[i][1];
    if (c < 0 || c >= kCols || r >= kRows) return false;
    if (r >= 0 && s.board[r][c] != 0) return false;
  }
  return true;
}

void lockPiece() {
  const Piece& p = kPieces[s.piece][s.rot & 3];
  const uint8_t color = static_cast<uint8_t>(s.piece + 1);
  for (int i = 0; i < 4; i++) {
    const int c = s.px + p.cells[i][0];
    const int r = s.py + p.cells[i][1];
    if (r >= 0 && r < kRows && c >= 0 && c < kCols) {
      s.board[r][c] = color;
    }
  }
}

int clearLines() {
  int cleared = 0;
  for (int r = kRows - 1; r >= 0; r--) {
    bool full = true;
    for (int c = 0; c < kCols; c++) {
      if (s.board[r][c] == 0) {
        full = false;
        break;
      }
    }
    if (full) {
      for (int rr = r; rr > 0; rr--) {
        memcpy(s.board[rr], s.board[rr - 1], kCols);
      }
      memset(s.board[0], 0, kCols);
      cleared++;
      r++;
    }
  }
  return cleared;
}

void spawnPiece() {
  s.piece = s.nextPiece;
  s.nextPiece = static_cast<int>(g_abi ? (g_abi->rng_u32() % 7u) : 0u);
  s.rot = 0;
  s.px = kCols / 2;
  s.py = 0;
  if (!pieceFits(s.piece, s.rot, s.px, s.py)) {
    s.gameOver = true;
  }
}

void scoreLines(int cl, int prevLevel) {
  if (cl > 0) {
    const int pts[] = {0, 100, 300, 500, 800};
    s.score += pts[cl] * (s.level + 1);
    s.lines += cl;
    s.level = s.lines / 10;
    if (cl >= 4) playLine4();
    else playLine1();
  }
  if (s.level > prevLevel) playLevelUp();
}

void resetGame() {
  memset(s.board, 0, sizeof(s.board));
  s.score = 0;
  s.lines = 0;
  s.level = 0;
  s.gameOver = false;
  s.lastDropMs = g_abi ? g_abi->time_millis() : 0u;
  s.rotaryAccum = 0;
  s.nextPiece = static_cast<int>(g_abi ? (g_abi->rng_u32() % 7u) : 0u);
  spawnPiece();
}

void onEnter(const KamiAppAbiV1* abi) {
  g_abi = abi;
  resetGame();
  if (g_abi) g_abi->display_set_chrome_bg(kScreenBg, false);
}

void onExit(void) {
  if (g_abi && g_abi->haptic_release) g_abi->haptic_release();
}

void onTick(uint32_t now) {
  if (!g_abi || s.gameOver) return;
  const int prevLevel = s.level;

  if (s.rotaryAccum >= 2) {
    if (pieceFits(s.piece, s.rot, s.px + 1, s.py)) {
      s.px++;
      playMove();
    }
    s.rotaryAccum = 0;
  } else if (s.rotaryAccum <= -2) {
    if (pieceFits(s.piece, s.rot, s.px - 1, s.py)) {
      s.px--;
      playMove();
    }
    s.rotaryAccum = 0;
  }

  if (now - s.lastDropMs >= static_cast<uint32_t>(dropInterval())) {
    if (pieceFits(s.piece, s.rot, s.px, s.py + 1)) {
      s.py++;
    } else {
      lockPiece();
      playLock();
      const int cl = clearLines();
      scoreLines(cl, prevLevel);
      spawnPiece();
      if (s.gameOver) playGameOver();
    }
    s.lastDropMs = now;
  }
}

void onInput(int32_t ev, int32_t delta) {
  if (!g_abi) return;
  g_abi->notify_activity();

  if (ev == KAMI_INPUT_BTN_A_PRESS) {
    if (s.gameOver) {
      resetGame();
      return;
    }
    const int newRot = (s.rot + 1) & 3;
    bool rotated = false;
    if (pieceFits(s.piece, newRot, s.px, s.py)) {
      s.rot = newRot;
      rotated = true;
    } else if (pieceFits(s.piece, newRot, s.px + 1, s.py)) {
      s.px++;
      s.rot = newRot;
      rotated = true;
    } else if (pieceFits(s.piece, newRot, s.px - 1, s.py)) {
      s.px--;
      s.rot = newRot;
      rotated = true;
    }
    if (rotated) playRotate();
    return;
  }

  if (ev == KAMI_INPUT_BTN_B_PRESS) {
    if (s.gameOver) {
      g_abi->nav_pop();
      return;
    }
    const int prevLevel = s.level;
    while (pieceFits(s.piece, s.rot, s.px, s.py + 1)) s.py++;
    lockPiece();
    const int cl = clearLines();
    if (cl > 0) scoreLines(cl, prevLevel);
    else playDrop();
    if (s.level > prevLevel) playLevelUp();
    spawnPiece();
    if (s.gameOver) playGameOver();
    s.lastDropMs = g_abi->time_millis();
    return;
  }

  if (ev == KAMI_INPUT_SCROLL) {
    s.rotaryAccum += delta;
  }
}

bool onChord(void) { return false; }

void onDraw(uint16_t* px, int16_t w, int16_t h) {
  if (!g_abi) return;
  g_abi->display_set_chrome_bg(kScreenBg, false);
  KappCanvas canvas(g_abi, px, w, h);

  syncBoardTiles();
  canvas.clearContent(kScreenBg);

  canvas.fillRect(static_cast<int16_t>(kBoardX - 1), static_cast<int16_t>(kBoardY - 1),
                  static_cast<int16_t>(kBoardW + 2), static_cast<int16_t>(kBoardH + 2), kGrid);
  canvas.fillRect(kBoardX, kBoardY, kBoardW, kBoardH, kBg);

  kapp_ui::addTileGrid(canvas, kBoardX, kBoardY, kBoardW, kBoardH,
                       g_boardTiles, kCols, kRows, kGap, kBg, kBg, false);

  char score[16];
  char level[16];
  char lines[16];
  snprintf(score, sizeof(score), "%d", s.score);
  snprintf(level, sizeof(level), "L %d", s.level);
  snprintf(lines, sizeof(lines), "%d ln", s.lines);

  canvas.setTextFont(1);
  canvas.setTextSize(2);
  canvas.setTextColor(TFT_WHITE, kScreenBg);
  ui::safe_area::drawLabel(canvas, score,
                           {tetris_layout::kScoreX, tetris_layout::kScoreY,
                            tetris_layout::kScoreW, tetris_layout::kScoreH},
                           TL_DATUM, 1);

  canvas.setTextSize(1);
  canvas.setTextColor(0x07E0, kScreenBg);
  ui::safe_area::drawLabel(canvas, level,
                           {tetris_layout::kLevelX, tetris_layout::kLevelY,
                            tetris_layout::kLevelW, tetris_layout::kLevelH},
                           TL_DATUM, 1);

  canvas.setTextColor(0x8410, kScreenBg);
  ui::safe_area::drawLabel(canvas, lines,
                           {tetris_layout::kLinesX, tetris_layout::kLinesY,
                            tetris_layout::kLinesW, tetris_layout::kLinesH},
                           TL_DATUM, 1);

  if (!s.gameOver) {
    const Piece& p = kPieces[s.piece][s.rot & 3];
    int ghostY = s.py;
    while (pieceFits(s.piece, s.rot, s.px, ghostY + 1)) ghostY++;
    for (int i = 0; i < 4; i++) {
      const int gc = s.px + p.cells[i][0];
      const int gr = ghostY + p.cells[i][1];
      if (gr >= 0 && gr < kRows && gc >= 0 && gc < kCols) {
        canvas.fillRect(static_cast<int16_t>(kBoardX + gc * kCellW + kGap),
                        static_cast<int16_t>(kBoardY + gr * kCell + kGap),
                        static_cast<int16_t>(kCellW - kGap * 2),
                        static_cast<int16_t>(kCell - kGap * 2), kGrid);
      }
    }
    for (int i = 0; i < 4; i++) {
      const int cc = s.px + p.cells[i][0];
      const int cr = s.py + p.cells[i][1];
      if (cr >= 0 && cr < kRows && cc >= 0 && cc < kCols) {
        canvas.fillRect(static_cast<int16_t>(kBoardX + cc * kCellW + kGap),
                        static_cast<int16_t>(kBoardY + cr * kCell + kGap),
                        static_cast<int16_t>(kCellW - kGap * 2),
                        static_cast<int16_t>(kCell - kGap * 2), kColors[s.piece + 1]);
      }
    }
  }

  const Piece& np = kPieces[s.nextPiece][0];
  for (int i = 0; i < 4; i++) {
    canvas.fillRect(static_cast<int16_t>(tetris_layout::kNextX + np.cells[i][0] * tetris_layout::kNextCell),
                    static_cast<int16_t>(tetris_layout::kNextY + np.cells[i][1] * tetris_layout::kNextCell),
                    tetris_layout::kNextBlock, tetris_layout::kNextBlock, kColors[s.nextPiece + 1]);
  }

  if (s.gameOver) {
    canvas.fillRect(tetris_layout::kGameOverX, tetris_layout::kGameOverY,
                    tetris_layout::kGameOverW, tetris_layout::kGameOverH, kBg);
    canvas.setTextFont(1);
    canvas.setTextSize(1);
    canvas.setTextColor(0xF800, kBg);
    ui::safe_area::drawLabel(canvas, "GAME OVER",
                             {tetris_layout::kGameOverX, tetris_layout::kGameOverY,
                              tetris_layout::kGameOverW, tetris_layout::kGameOverH},
                             MC_DATUM, 1);
  }

  g_abi->display_mark_all_dirty();
}

const KamiCAppDescriptor kDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION, "tetris", "Tetris",
    onEnter, onExit, onTick, onInput, onChord, onDraw,
};

}  // namespace

KAPP_DEFINE_ENTRY(kDesc)
