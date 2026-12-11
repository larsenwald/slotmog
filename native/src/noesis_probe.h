#pragma once

#include "ui.h"

namespace noesis_probe
{
void Install(ui::LogFn log);
void Arm();
void RequestVisible(bool show);
}
