#include "common.h"
#include <algorithm>
#include <libtwl/gfx/gfx.h>
#include <libtwl/gfx/gfxWindow.h>
#include <libtwl/gfx/gfxBackground.h>
#include <libtwl/gfx/gfxOam.h>
#include <libtwl/sys/sysPower.h>
#include "Gui/Animation/LinearCurve.h"
#include "Gui/OamBuilder.h"
#include "SplashScreen.h"


static constexpr int revealFrames = 24;
static constexpr int splashFrames = 84;

void SplashScreen::Initialize()
{
    REG_BG0CNT = 0x0602;
    // Window 0 hides the unrevealed title, leaving the mascot and credits visible.
    gfx_setWindow0(0, 80, 255, 112);
    REG_WININ = 1 << 4;
    REG_WINOUT = (1 << 0) | (1 << 4);
    REG_DISPCNT = 0x10000 | (1 << 8) | (1 << 12) | (1 << 4) | (1 << 13);
    REG_BLDCNT = 0;
    sys_setMainEngineToTopScreen();

    _mainOamManager.Clear();
    _mainOamManager.Apply(GFX_OAM_MAIN);
    _frame = 0;
    _titleReveal = Animator<int>(-43, 174, revealFrames, &gLinearCurve);
}

void SplashScreen::VBlank()
{
    if (IsFinished())
        return;

    _mainOamManager.Clear();
    if (_frame < revealFrames)
    {
        _titleReveal.Update();
        int x = _titleReveal.GetValue();
        gfx_setWindow0(std::max(0, x + 20), 80, 255, 112);
        OamBuilder::OamWithSize<64, 32>(x, 83, 512 >> 5)
            .WithPalette16(1)
            .WithPriority(3)
            .Build(_mainOamManager.AllocOams(1)[0]);
    }
    else
    {
        static constexpr int bounce[] = {
            -18, -17, -15, -12, -8, -3, 2, 3, 1, -2, -4, -4, -3, -1, 0, 1, 0
        };
        unsigned int step = _frame - revealFrames;
        int offset = step < sizeof(bounce) / sizeof(bounce[0]) ? bounce[step] : 0;
        OamBuilder::OamWithSize<32, 32>(185, 77 + offset, 0)
            .WithPalette16(0)
            .WithPriority(3)
            .Build(_mainOamManager.AllocOams(1)[0]);
    }

    _mainOamManager.Apply(GFX_OAM_MAIN);
    REG_MASTER_BRIGHT = 0;
    _frame++;
}

bool SplashScreen::IsFinished()
{
    return _frame >= splashFrames;
}
