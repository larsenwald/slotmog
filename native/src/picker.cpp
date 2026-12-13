#include "picker.h"

namespace picker
{

// TODO not usable until equip, drag and the context menu are blocked during a session
bool Install(const Callbacks&)
{
    return false;
}
void Open(uint64_t, const char*, int) {}
bool Active()
{
    return false;
}

}
