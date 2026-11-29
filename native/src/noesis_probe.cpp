#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
#include "noesis_probe.h"
#include "MinHook.h"
#include <atomic>
#include <cstring>
#include <intrin.h>
#include <windows.h>

namespace noesis_probe
{
namespace
{
// DX11 4.1.1.7854485, build check has to run first
constexpr uintptr_t kParseXaml = 0x45c3cc0;
constexpr uintptr_t kSetDataContext = 0x45aa500;
constexpr uintptr_t kGetDataContext = 0x45aa4d0;
constexpr uintptr_t kAfterWidgetSetDataContext = 0x20ef38b;
constexpr uintptr_t kFindName = 0x45ac330;
constexpr uintptr_t kGetItemsSource = 0x4624a10;
constexpr uintptr_t kGetTypeName = 0x45d8230;

constexpr char kXaml[] = R"xaml(<ls:UIWidget
  xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
  xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
  xmlns:ls="clr-namespace:ls;assembly=Code">
  <Grid x:Name="ContentRoot">
    <ItemsControl x:Name="SlotmogProbeRows" ItemsSource="{Binding CurrentPlayer.TargetActions}">
      <ItemsControl.ItemTemplate>
        <DataTemplate><ls:LSButton Content="{Binding Header}" IsEnabled="{Binding IsEnabled}"/></DataTemplate>
      </ItemsControl.ItemTemplate>
    </ItemsControl>
  </Grid>
</ls:UIWidget>)xaml";

using SetContext = void (*)(void*, void*);
using Getter = void* (*)(void*);
uintptr_t base;
ui::LogFn log;
SetContext setOriginal;
bool installed;
std::atomic<bool> armed{false};

template <typename T>
T At(uintptr_t rva)
{
    return reinterpret_cast<T>(base + rva);
}

const char* TypeName(void* component)
{
    if (!component)
        return "(null)";
    void* type = (*static_cast<Getter**>(component))[2](component);
    using GetName = const char* (*)(void*);
    const char* name = type ? At<GetName>(kGetTypeName)(type) : nullptr;
    return name ? name : "(unnamed)";
}

void CheckBindings(void* root, void* context)
{
    using FindName = void* (*)(void*, const char*);
    const char* rootType = TypeName(root);
    if (std::strcmp(rootType, "ls.UIWidget") != 0)
    {
        log("noesisprobe: unexpected root type %s", rootType);
        return;
    }
    setOriginal(root, context);
    void* actual = At<Getter>(kGetDataContext)(root);
    void* rows = At<FindName>(kFindName)(root, "SlotmogProbeRows");
    const char* rowsType = TypeName(rows);
    log("noesisprobe: contextType=%s rowsType=%s", TypeName(context), rowsType);
    bool foundItems = std::strcmp(rowsType, "ItemsControl") == 0;
    void* rowsContext = foundItems ? At<Getter>(kGetDataContext)(rows) : nullptr;
    void* source = foundItems ? At<Getter>(kGetItemsSource)(rows) : nullptr;
    log("noesisprobe: root=%p context=%p rootDC=%p rows=%p rowsDC=%p itemsSource=%p",
        root, context, actual, rows, rowsContext, source);
    setOriginal(root, nullptr);
}

void RunDetached(void* context)
{
    using Parse = void** (*)(void**, const char*);
    void* root = nullptr;
    At<Parse>(kParseXaml)(&root, kXaml);
    if (!root)
    {
        log("noesisprobe: parse returned null");
        return;
    }
    CheckBindings(root, context);
    // ParseXaml gives us one ref, drop it.
    // Stock loader at 0x1420c2780 does the same thing.
    auto* count = reinterpret_cast<volatile LONG*>(static_cast<char*>(root) + 8);
    if (InterlockedDecrement(count) == 0)
    {
        using Destroy = void (*)(void*);
        (*static_cast<Destroy**>(root))[4](root);
    }
    log("noesisprobe: released detached root");
}

void OnSetDataContext(void* element, void* context)
{
    auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    setOriginal(element, context);
    if (context && caller == base + kAfterWidgetSetDataContext && armed.exchange(false))
        RunDetached(context);
}
}

void Install(uintptr_t imageBase, ui::LogFn logger)
{
    base = imageBase;
    log = logger;
    auto status = MH_CreateHook(At<void*>(kSetDataContext), reinterpret_cast<void*>(&OnSetDataContext),
                                reinterpret_cast<void**>(&setOriginal));
    installed = status == MH_OK;
    log("noesisprobe: hook creation status %d", static_cast<int>(status));
}

void Arm()
{
    if (installed)
    {
        armed.store(true);
        log("noesisprobe: armed");
    }
    else
    {
        log("noesisprobe: no hook");
    }
}
}
#endif
