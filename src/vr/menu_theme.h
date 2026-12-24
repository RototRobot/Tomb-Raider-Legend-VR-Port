#pragma once

// The look of the game's main and pause menus in VR ([vr] menu_style): the
// shapes and colours that replace the game's flat grey boxes. Pure logic,
// tested in mathtest; ui_space.cpp draws them where the game drew its own.

namespace trlvr
{
    // Screen place 0..1 (y down) and a colour as the game's 2D drawing takes
    // it: bytes red, green, blue, alpha from the lowest, 128 = full.
    struct MenuThemeVertex
    {
        float x, y;
        unsigned color;
    };

    enum MenuBoxStyle
    {
        MenuBoxLeave,       // the game's own look
        MenuBoxPanel,       // dark, in a bronze frame
        MenuBoxSelected,    // the highlighted entry: gold, glowing
        MenuBoxLine,        // a dividing line: gold, fading to the right
        MenuBoxBackdrop,    // a panel's plain shape, for what shows through
    };

    // What a box of that place and colour becomes; `highlight` when the menu
    // draws it as its highlight bar.
    MenuBoxStyle menu_box_style(float x0, float y0, float x1, float y1,
                                unsigned color, bool highlight);

    // Evens out the game's spacing: panels a little larger, the highlight a
    // little smaller, so it keeps the same distance to the frame all round
    // and the rows do not touch.
    void menu_box_fit(MenuBoxStyle style, float* x0, float* y0, float* x1,
                      float* y1);

    // The box in that style as quads (four vertices each: top left, top
    // right, bottom left, bottom right, always the same way round). aspect:
    // width of the screen over its height; fade 0..1; opacity: how dark a
    // panel's inside is (0..1). Returns the number of
    // vertices, 0 when they do not fit.
    const int kMenuBoxVertices = 640;
    int menu_box_mesh(MenuBoxStyle style, float x0, float y0, float x1,
                      float y1, float aspect, float fade, float opacity,
                      MenuThemeVertex* out, int capacity);

    // The game's text colours for this look: white to warm white, its cyan
    // titles to gold, everything else as it is.
    unsigned menu_text_color(unsigned color);

    // The yellow of the version number on the main menu.
    bool menu_text_yellow(unsigned color);
}
