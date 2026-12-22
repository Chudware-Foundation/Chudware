// Design Calculators: bolts, welds, shafts, gears and the other machine-element calculators.
//
// The list, every input form and every answer come from the engine (design_calc_list and
// design_calc, contracts/design_calc.md), so a calculator added there needs no work here.
#pragma once

struct AppState;

namespace ui {

// Draw the window while it is open. Called once per frame from the main draw loop.
void drawDesignCalcPanel(AppState& st);

// Open the window on one calculator, for example "bolt_select".
void openDesignCalc(const char* calcId);

}  // namespace ui
