#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
#include "noesis_probe.h"
#include "picker.h"
#include "MinHook.h"
#include "game_addresses.h"
#include <atomic>
#include <cstring>
#include <windows.h>

namespace noesis_probe
{
namespace
{
using AddressId = game_addresses::Id;
// needs the probe signatures resolved first
constexpr auto kParseXaml = AddressId::ParseXaml;
constexpr auto kSetDataContext = AddressId::SetDataContext;
constexpr auto kGetDataContext = AddressId::GetDataContext;
constexpr auto kFindName = AddressId::FindName;
constexpr auto kFindTemplateName = AddressId::FindTemplateName;
constexpr auto kGetItemsSource = AddressId::GetItemsSource;
constexpr auto kGetTypeName = AddressId::GetTypeName;
constexpr auto kUpdateWidgets = AddressId::UpdateWidgets;
constexpr auto kGetChildren = AddressId::GetChildren;
constexpr auto kCollectionCount = AddressId::CollectionCount;
constexpr auto kCollectionGet = AddressId::CollectionGet;
constexpr auto kCollectionAdd = AddressId::CollectionAdd;
constexpr auto kCollectionRemove = AddressId::CollectionRemove;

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

constexpr char kVisibleXaml[] = R"xaml(<ls:UIWidget
  xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
  xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
  xmlns:ls="clr-namespace:ls;assembly=Code"
  HorizontalAlignment="Right" VerticalAlignment="Top" Margin="0,36,24,0"
  Focusable="False" IsHitTestVisible="False" Panel.ZIndex="100">
  <Border x:Name="SlotmogVisibleProbeMarker" BorderThickness="1"
          Background="#EE15111B" BorderBrush="#FFD4AA68" Padding="24,12">
    <TextBlock Text="Slotmog native UI probe" Foreground="#FFF4DFB7" FontSize="24"/>
  </Border>
</ls:UIWidget>)xaml";

using SetContext = void (*)(void*, void*);
using Getter = void* (*)(void*);
using FindName = void* (*)(void*, const char*);
using Parse = void** (*)(void**, const char*);
using UpdateWidgets = void (*)(uint8_t*);
ui::LogFn log;
SetContext setOriginal;
UpdateWidgets updateOriginal;
bool installed;
bool visibleInstalled;
std::atomic<bool> armed{false};
enum class Request
{
    None,
    Show,
    Hide
};
std::atomic<Request> visibleRequest{Request::None};

template <typename T>
T At(AddressId id)
{
    return game_addresses::Get<T>(id);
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

void Release(void* component)
{
    if (!component)
        return;
    auto* count = reinterpret_cast<volatile LONG*>(static_cast<char*>(component) + 8);
    using Destroy = void (*)(void*);
    if (InterlockedDecrement(count) == 0)
        (*static_cast<Destroy**>(component))[4](component);
}

void CheckBindings(void* root, void* context)
{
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
    Release(root);
    log("noesisprobe: released detached root");
}

void OnSetDataContext(void* element, void* context)
{
    setOriginal(element, context);
    if (context && armed.exchange(false))
        RunDetached(context);
}

void* ChildAt(void* collection, int index)
{
    void* child = nullptr;
    At<void** (*)(void*, void**, int)>(kCollectionGet)(
        static_cast<uint8_t*>(collection) + 0x10, &child, index);
    return child; // retained
}

int ChildCount(void* collection)
{
    return At<int (*)(void*)>(kCollectionCount)(static_cast<uint8_t*>(collection) + 0x10);
}

void* InventoryGrid(void* contentRoot)
{
    void* children = At<Getter>(kGetChildren)(contentRoot);
    if (!children)
        return nullptr;
    void* inventory = nullptr;
    const int count = ChildCount(children);
    const auto findTemplateName = At<FindName>(kFindTemplateName);
    int widgets = 0;
    for (int i = 0; i < count; ++i)
    {
        void* child = ChildAt(children, i);
        if (std::strcmp(TypeName(child), "ls.UIWidget") == 0)
        {
            ++widgets;
            void* panel = findTemplateName(child, "CharacterPanelContents");
            void* column = findTemplateName(child, "InventoryColumn");
            if (panel || column)
            {
                void* context = At<Getter>(kGetDataContext)(child);
                log("noesisvisible: template host %p context=%s panel=%p (%s) column=%p (%s)",
                    child, TypeName(context), panel, TypeName(panel), column, TypeName(column));
            }
            if (std::strcmp(TypeName(panel), "Grid") == 0 &&
                std::strcmp(TypeName(column), "Grid") == 0 && panel != column)
            {
                if (inventory)
                {
                    log("noesisvisible: more than one CharacterPanel");
                    Release(child);
                    return nullptr;
                }
                inventory = column;
            }
        }
        Release(child);
    }
    if (!inventory)
        log("noesisvisible: searched templates of %d mounted widgets (%d children)", widgets, count);
    return inventory; // CharacterPanel owns it
}

void ApplyVisibleRequest(void* grid, Request request)
{
    void* children = At<Getter>(kGetChildren)(grid);
    if (!children)
    {
        log("noesisvisible: no children");
        return;
    }
    const int count = ChildCount(children);
    for (int i = 0; i < count; ++i)
    {
        void* child = ChildAt(children, i);
        bool isProbe = std::strcmp(TypeName(child), "ls.UIWidget") == 0 &&
                       At<FindName>(kFindName)(child, "SlotmogVisibleProbeMarker");
        if (isProbe && request == Request::Hide)
        {
            At<void (*)(void*, void*)>(kCollectionRemove)(children, child);
            log("noesisvisible: removed probe from InventoryColumn %p", grid);
        }
        Release(child);
        if (isProbe)
        {
            if (request == Request::Show)
                log("noesisvisible: probe already in InventoryColumn %p", grid);
            return;
        }
    }
    if (request == Request::Hide)
        return;
    void* root = nullptr;
    At<Parse>(kParseXaml)(&root, kVisibleXaml);
    if (std::strcmp(TypeName(root), "ls.UIWidget") == 0 &&
        At<FindName>(kFindName)(root, "SlotmogVisibleProbeMarker"))
    {
        const int index = At<int (*)(void*, void*)>(kCollectionAdd)(children, root);
        log("noesisvisible: inventory=%p root=%p childIndex=%d", grid, root, index);
    }
    else
    {
        log("noesisvisible: parse failed");
    }
    Release(root);
}

void OnUpdateWidgets(uint8_t* manager)
{
    updateOriginal(manager);
    picker::UpdateStockProbe(manager);
    const auto request = visibleRequest.exchange(Request::None);
    if (request == Request::None)
        return;
    auto layerOwner = *reinterpret_cast<uint8_t**>(manager + 0xe0);
    auto windowManager = layerOwner ? *reinterpret_cast<uint8_t**>(layerOwner + 0x60) : nullptr;
    auto contentRoot = windowManager ? *reinterpret_cast<void**>(windowManager + 0x2e8) : nullptr;
    log("noesisvisible: layerOwner %p windowManager %p contentRoot %p (%s)", layerOwner, windowManager, contentRoot, contentRoot ? TypeName(contentRoot) : "-");
    void* inventory = contentRoot ? InventoryGrid(contentRoot) : nullptr;
    if (inventory)
    {
        ApplyVisibleRequest(inventory, request);
    }
    else
    {
        log("noesisvisible: not exactly one InventoryColumn");
    }
}
}

void Install(ui::LogFn logger)
{
    log = logger;
    auto status = MH_CreateHook(At<void*>(kSetDataContext), reinterpret_cast<void*>(&OnSetDataContext),
                                reinterpret_cast<void**>(&setOriginal));
    installed = status == MH_OK;
    log("noesisprobe: hook creation status %d", static_cast<int>(status));
    status = MH_CreateHook(At<void*>(kUpdateWidgets), reinterpret_cast<void*>(&OnUpdateWidgets),
                           reinterpret_cast<void**>(&updateOriginal));
    visibleInstalled = status == MH_OK;
    log("noesisvisible: hook creation status %d", static_cast<int>(status));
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

void RequestVisible(bool show)
{
    if (!visibleInstalled)
    {
        log("noesisvisible: no hook");
        return;
    }
    visibleRequest.store(show ? Request::Show : Request::Hide);
    log("noesisvisible: %s requested", show ? "show" : "hide");
}
}
#endif
