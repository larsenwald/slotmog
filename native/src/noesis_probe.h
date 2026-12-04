#pragma once

#include "ui.h"

namespace noesis_probe
{
void Install(uintptr_t imageBase, ui::LogFn log);
void Arm();
void RequestVisible(bool show);
}
