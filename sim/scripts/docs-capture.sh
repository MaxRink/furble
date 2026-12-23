#!/bin/sh

# Regenerate the docs/img walkthrough screenshots across the boards x themes x
# pages matrix. This rebuilds the simulator once per panel class (without the
# rig build so the shipped header title renders), then drives the capture
# scenarios for each theme with every optional feature enabled.
#
# Two generated images depend on the built binary rather than on the page: the
# Device info and About heap rows come from the modelled allocator, so a rebuild
# from a different revision changes those figures and nothing else. Two runs of
# one binary are byte-identical. Do not add a gate that compares a fresh render
# with the committed bytes.
#
# Output layout:
#   docs/img/<page>.png                  default/dark detail set, StickS3 135x240
#   docs/img/<board>/<theme>/<page>.png  representative gallery, every cell
#   docs/img/<board>/pages/<page>.png    complete default-theme page set, all boards
#   docs/img/<board>/boot-splash.png     boot splash, one per board (theme neutral)
#   docs/img/scroll/<theme>/<page>-N.png long-page scroll frames, StickS3
#   docs/img/textsize/<size>/<page>.png  text-size gallery, StickS3
#   docs/img/states/<page>.png           error and empty states, StickS3
#
# The PNGs are rewritten losslessly with tools/optimize_png.py afterwards so a
# flat-colour UI panel stays small in the repository. Existing docs/wiki/img
# mirrors are refreshed from the same files when they are present.
#
# Env overrides:
#   FURBLE_LVGL_DIR / FURBLE_DEP_ROOT  passed through to sim/build.sh
#   FURBLE_SIM_BOARDS      space list of boards to build
#                          (default: s3 stickc core tdeck twatch-ultra tbeam-supreme)
#   FURBLE_SIM_BUILD_ROOT  where per-board build trees live (default sim/build-docs)
#   SDL_VIDEODRIVER        pixel readback needs a real surface; on Linux wrap the
#                          whole script in xvfb-run with SDL_VIDEODRIVER=x11.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
IMG="$ROOT/docs/img"
BUILD_ROOT=${FURBLE_SIM_BUILD_ROOT:-"$ROOT/sim/build-docs"}
BOARDS=${FURBLE_SIM_BOARDS:-"s3 stickc core tdeck twatch-ultra tbeam-supreme"}

# The three shipped themes, as "slug<TAB>name". The name is the exact
# Settings::THEME string; the slug names the output subdirectory.
THEMES="default	Default
dark	Dark
mono	Mono Furble"

: "${SDL_AUDIODRIVER:=dummy}"
export SDL_AUDIODRIVER

# Board -> (furble board macro, M5GFX board, non-touch layout). Every modeled
# board is physical-key hardware: the Sticks, the M5Stack Core Basic and the
# LilyGO boards all use the non-touch layout. Core2 touch remains a supplemental
# scenario lane.
board_furble() {
  case "$1" in
    s3) echo FURBLE_M5STICKS3 ;;
    stickc) echo FURBLE_M5STICKC ;;
    core) echo FURBLE_M5COREX ;;
    tdeck) echo FURBLE_LILYGO_TDECK ;;
    twatch-ultra) echo FURBLE_LILYGO_TWATCH_ULTRA ;;
    tbeam-supreme) echo FURBLE_LILYGO_TBEAM_SUPREME ;;
  esac
}
board_m5gfx() {
  case "$1" in
    s3) echo board_M5StickS3 ;;
    stickc) echo board_M5StickC ;;
    core) echo board_M5Stack ;;
    tdeck|twatch-ultra|tbeam-supreme) echo board_M5StampS3 ;;
  esac
}
board_notouch() {
  echo 1
}

# Board -> full default-theme page scenario. The Stick boards (StickS3 and
# StickC) offer the Legend placement, so their complete walk includes it; the
# Core and all three LilyGO layouts do not render that entry and use the same
# walk without it.
board_pages_script() {
  case "$1" in
    core|tdeck|twatch-ultra|tbeam-supreme) echo docs-screenshots-nolegend.txt ;;
    *) echo docs-screenshots.txt ;;
  esac
}

build_board() {
  board=$1
  echo "=== building sim for $board ==="
  FURBLE_SIM_RIG=0 \
  FURBLE_SIM_BUILD_DIR="$BUILD_ROOT/$board" \
  FURBLE_SIM_FURBLE_BOARD="$(board_furble "$board")" \
  FURBLE_SIM_M5GFX_BOARD="$(board_m5gfx "$board")" \
    sh "$ROOT/sim/build.sh"
}

# Run one capture scenario with the optional-feature env applied. Args:
#   $1 board  $2 script  $3 out-dir  $4 theme-name  [$5 splash-png]
run_capture() {
  board=$1
  script=$2
  outdir=$3
  theme=$4
  splash=${5:-}
  case "$script" in
    sim/*) script_path="$ROOT/$script" ;;
    *) script_path="$ROOT/sim/scripts/$script" ;;
  esac
  mkdir -p "$outdir"
  env \
    FURBLE_SIM_THEME="$theme" \
    FURBLE_SIM_IR=1 \
    FURBLE_SIM_FEEDBACK=1 \
    FURBLE_SIM_SD=1 \
    FURBLE_SIM_NO_TOUCH="$(board_notouch "$board")" \
    ${splash:+FURBLE_SIM_CAPTURE_SPLASH="$splash"} \
    "$BUILD_ROOT/$board/furble-sim" --script "$script_path" --out "$outdir"
}

for board in $BOARDS; do
  build_board "$board"

  # Clear generated subdirectories so a page that no longer exists on a panel
  # cannot linger in the gallery or page set.
  mkdir -p "$IMG/$board"
  rm -rf "$IMG/$board/pages" "$IMG/$board/default" "$IMG/$board/dark" "$IMG/$board/mono"

  # Boot splash is drawn straight to the panel and does not depend on the theme,
  # so capture it once per board via the splash env hook. smoke.txt just needs to
  # reach exit; its own captures land in a scratch dir we discard.
  run_capture "$board" smoke.txt "$BUILD_ROOT/$board/scratch" Default \
    "$IMG/$board/boot-splash.png"

  # Per-theme representative gallery for this board.
  printf '%s\n' "$THEMES" | while IFS='	' read -r slug name; do
    [ -n "$slug" ] || continue
    run_capture "$board" docs-gallery.txt "$IMG/$board/$slug" "$name"
  done

  # StickS3's complete default-theme page set is captured below together with
  # the flat primary set so its binary-dependent images are rendered once.
  if [ "$board" != "s3" ]; then
    run_capture "$board" "$(board_pages_script "$board")" "$IMG/$board/pages" Default
  fi
done

# Primary detailed set: StickS3, default and dark themes, flat into docs/img so
# the per-section walkthrough embeds resolve. The single default pass writes the
# complete page set into docs/img/s3/pages and is copied flat into docs/img;
# the heap-dependent pages are not rendered a second time.
case " $BOARDS " in
  *" s3 "*)
    run_capture s3 docs-screenshots.txt "$IMG/s3/pages" Default
    cp "$IMG/s3/pages/"*.png "$IMG/"
    run_capture s3 docs-screenshots-dark.txt "$IMG" Dark

    # Feedback Volume page. The Volume row only exists while the selected
    # output includes sound, and the passes above have to keep the shipped Off
    # output, so this page gets its own run with the Sound output seeded.
    # Default theme only: the walkthrough embeds the one picture.
    run_capture s3 docs-screenshots-volume.txt "$IMG" Default

    # Scroll strips for the settings pages that are taller than the StickS3
    # panel, so the walkthrough pictures every row of a scrolling page and not
    # just its top. The frames land as docs/img/scroll/<theme>/<page>-N.png.
    run_capture s3 docs-scroll.txt "$IMG/scroll/default" Default
    run_capture s3 docs-scroll.txt "$IMG/scroll/dark" Dark

    # Text size gallery: StickS3, default theme, each Text size option.
    # run_capture inherits FURBLE_SIM_TEXTSIZE from the environment (env adds
    # to it, it does not clear it), so the same representative pages render at
    # each size under docs/img/textsize/<size>/. The s3 build already exists
    # from the loop above.
    for size in small normal large; do
      FURBLE_SIM_TEXTSIZE="$size" \
        run_capture s3 docs-textsize.txt "$IMG/textsize/$size" Default
    done

    # Error and empty states. The first scenario covers a fresh device and a
    # completed scan; the two certified end-to-end scenarios supply the error
    # dialogs with their own guards.
    rm -rf "$IMG/states"
    run_capture s3 docs-states.txt "$IMG/states" Default
    run_capture s3 sim/scenarios/e2e/connect-error-notouch-dismiss.txt "$IMG/states" Default
    run_capture s3 sim/scenarios/e2e/scan-already-saved.txt "$IMG/states" Default
    ;;
  *)
    echo "docs-capture: s3 not in FURBLE_SIM_BOARDS, skipping the flat primary, scroll, text-size and state set" >&2
    ;;
esac

# Lossless, deterministic PNG recompression keeps the committed screenshots
# small. The simulator writes stored-deflate RGB files; these panels have flat
# palettes that compress by more than an order of magnitude.
python3 "$ROOT/tools/optimize_png.py" "$IMG"

# Keep the existing hand-published wiki mirrors in step with docs/img. Only
# existing mirror files are refreshed; the wiki is generated from docs/.
if [ -d "$ROOT/docs/wiki/img" ]; then
  for wiki in "$ROOT/docs/wiki/img/"*.png; do
    [ -f "$wiki" ] || continue
    name=$(basename "$wiki")
    if [ -f "$IMG/$name" ]; then
      cp "$IMG/$name" "$wiki"
    fi
  done
fi

echo "docs screenshots regenerated under $IMG"
