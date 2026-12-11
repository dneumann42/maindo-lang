#include "layout.hpp"
#include "../classes/methods.hpp"
#include "../runtime/state.hpp"

#include <cmath>
#include <limits>
#include <unordered_set>

namespace maindo
{
extern "C" void md_layout_operator(std::uint64_t index, NativeProcedure operation)
{
    runtime_detail::pin_running_image();
    runtime_detail::modules->layout_methods.at(index) = operation;
}

namespace
{
using class_detail::MethodReadLock;

bool matches_native_binary(const GenericRef &generic, NativeProcedure expected, bool comparison)
{
    static const Type numeric{"Number", {}};
    static const Type arithmetic{"Function", {{"Self", {}}, {"Object", {}}, {"Object", {}}}};
    static const Type comparison_type{"Function", {{"Self", {}}, {"Object", {}}, {"Boolean", {}}}};
    const MethodReadLock lock;
    const auto &methods = generic->methods;
    return expected && generic->signature == (comparison ? comparison_type : arithmetic) &&
        methods.size() == 1 && methods.front().implementation.native == expected &&
        methods.front().types.size() == 2 && methods.front().types[0] == numeric &&
        methods.front().types[1] == numeric;
}

bool native_widget_measure(const Object &value)
{
    const auto *generic = value.get_if<GenericRef>();
    if (!generic) return false;
    static const Type signature{"Function", {{"Self", {}}, {"Number", {}}, {"Extent", {}}}};
    static const std::vector<Type> parameters{{"Function", {{"Number", {}}, {"Extent", {}}}}, {"Number", {}}};
    const MethodReadLock lock;
    const auto &methods = (*generic)->methods;
    if ((*generic)->signature != signature || methods.size() != 1 ||
        methods.front().types != parameters) return false;
    const auto &source = methods.front().implementation.source;
    // The implicit widget measurer is equivalent to this forwarding method.
    return source && !source->captures &&
        source->code->expression == "(lambda callback (Number -> Extent) width Number -> Extent {(callback width)})";
}

bool native_layout_math()
{
    auto *modules = runtime_detail::modules;
    if (!modules) return false;
    runtime_detail::ExecutionLock execution(modules);
    if (named_type("Number") || named_type("Int") || named_type("Real")) return false;
    static const auto names = [] {
        std::array<std::string, layout_operators.size()> keys;
        for (std::size_t i = 0; i < keys.size(); ++i)
            keys[i] = "maindo:Core." + std::string(layout_operators[i]);
        return keys;
    }();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        const auto slot = modules->slots.find(names[i]);
        if (slot == modules->slots.end()) return false;
        const auto *generic = slot->second.value.get_if<GenericRef>();
        if (!generic || !matches_native_binary(*generic, modules->layout_methods[i], i >= 4))
            return false;
    }
    return true;
}

struct Unsupported {};

const Object &field(const Object &value, std::string_view key)
{
    const auto *structure = value.get_if<Struct>();
    const auto *record = structure ? &structure->fields : value.get_if<Record>();
    if (!record) throw Unsupported{};
    const auto found = record->values.find(key);
    if (found == record->values.end()) throw Unsupported{};
    return found->second;
}

double number(const Object &value)
{
    if (const auto *integer = value.get_if<Int>()) return static_cast<double>(integer->value);
    if (const auto *real = value.get_if<Real>()) return real->value;
    throw Unsupported{};
}

double dimension(double value)
{
    if (!std::isfinite(value) || value < 0) throw Unsupported{};
    return value;
}

enum Kind { Fixed, Fit, Grow };
enum Align { Start, Center, End, Between, Around, Evenly };
constexpr double infinity = std::numeric_limits<double>::infinity();

int option(const Object &value, std::initializer_list<std::string_view> names)
{
    if (const auto *symbol = value.get_if<Symbol>())
        if (auto found = std::ranges::find(names, symbol->name); found != names.end())
            return static_cast<int>(found - names.begin());
    throw Unsupported{};
}

int alignment(const Object &value)
{
    return option(value, {"Start", "Center", "End", "Between", "Around", "Evenly"});
}

double smaller(double a, double b) { return a < b ? a : b; }
double larger(double a, double b) { return a < b ? b : a; }
double clamp(double x, double low, double high) { return larger(low, smaller(x, high)); }

struct Axis
{
    Kind kind;
    double basis, weight, minimum, maximum, before, after;
    double size = 0, min_content = 0, position = 0;

    double padding() const { return before + after; }
    double inner() const { return size - padding(); }
    double floor() const { return kind == Fixed ? size : clamp(min_content, minimum, maximum); }
};

struct Work
{
    std::array<Axis, 2> axes;
    double gap;
    int main, align, justify, align_self, justify_self;
    const Object &id;
    const Object &content;
    const Object *widget = nullptr;
    const Object *text = nullptr;
    double unwrapped_height = 0;
    double text_scale = 1;
    bool hooks = false;
    std::vector<Work> children{};
};

struct Resolve
{
    std::array<double, 4> units;
    ClassRef node_class;
    ClassRef widget_class;

    static void require_instance(const Object &value, const ClassRef &expected)
    {
        const auto *instance = value.get_if<Struct>();
        if (!instance || !expected || instance->klass != expected || !expected->fields ||
            instance->fields.values.size() != expected->fields->size()) throw Unsupported{};
    }

    double length(const Object &value) const
    {
        const auto unit = option(field(value, "unit"), {"Pixels", "ViewWidth", "ViewHeight", "TextUnits"});
        return dimension(number(field(value, "value")) * units[unit]);
    }

    Axis axis(const Object &settings, const Object &before, const Object &after,
              std::optional<double> root_size) const
    {
        const double pad_before = length(before);
        const double pad_after = length(after);
        if (root_size) return {Fixed, *root_size, 1, 0, infinity, pad_before, pad_after};
        const auto kind = static_cast<Kind>(option(field(settings, "kind"), {"FixedSize", "FitSize", "GrowSize"}));
        const double min = length(field(settings, "minimum"));
        const auto &max = field(settings, "maximum");
        return {kind, length(field(settings, "basis")), dimension(number(field(settings, "weight"))),
                min, max.get_if<Nothing>() ? infinity : larger(min, length(max)), pad_before, pad_after};
    }

    Work tree(const Object &source, bool widgets, std::optional<std::array<double, 2>> root = {}) const
    {
        if (widgets) require_instance(source, widget_class);
        const auto &value = widgets ? field(source, "layout") : source;
        require_instance(value, node_class);
        const auto &padding = field(value, "padding");
        const auto self = [&](std::string_view name) {
            const auto &entry = field(value, name);
            if (entry.get_if<Nothing>()) return -1;
            const auto mode = alignment(entry);
            if (mode > End) throw Unsupported{};
            return mode;
        };
        const auto &id = field(value, "id");
        if (!id.get_if<String>()) throw Unsupported{};
        Work result{{
            axis(field(value, "width"), field(padding, "left"), field(padding, "right"),
                 root ? std::optional((*root)[0]) : std::nullopt),
            axis(field(value, "height"), field(padding, "top"), field(padding, "bottom"),
                 root ? std::optional((*root)[1]) : std::nullopt)},
            length(field(value, "gap")), option(field(value, "direction"), {"LayoutX", "LayoutY"}),
            alignment(field(value, "align")), alignment(field(value, "justify")),
            self("align-self"), self("justify-self"), id, field(value, "content")};
        if (result.align > End) throw Unsupported{};
        const auto *template_children = field(value, "children").get_if<List>();
        const auto *children = field(source, "children").get_if<List>();
        if (!children || !template_children || (widgets && !template_children->items.empty()) ||
            (!result.content.get_if<Nothing>() && !children->items.empty())) throw Unsupported{};
        if (widgets)
        {
            result.widget = &source;
            result.hooks = !field(source, "after-layout").get_if<Nothing>();
            const auto &text = field(source, "text");
            const auto *str = text.get_if<String>();
            if (!str || !field(source, "name").get_if<String>() || !field(source, "id").get_if<String>())
                throw Unsupported{};
            if (result.content.get_if<Nothing>() && children->items.empty() && !str->text.empty())
            {
                result.text = &text;
                const auto &font = field(source, "font");
                result.text_scale = larger(1, std::min(192.0, number(field(font, "size"))) / 16);
            }
            const auto &scroll = field(source, "scroll-offset");
            if (!scroll.get_if<Nothing>())
            {
                const auto *ref = scroll.get_if<SharedRef>();
                if (!ref || !ref->value || !is_number(*ref->value->snapshot())) throw Unsupported{};
            }
        }
        result.children.reserve(children->items.size());
        for (const auto &child : children->items)
        {
            result.children.push_back(tree(child, widgets));
            result.hooks |= result.children.back().hooks;
        }
        return result;
    }
};

double gaps(std::size_t count, double gap) { return count ? gap * (count - 1) : 0; }

double free_space(const Work &node, int axis)
{
    double span = gaps(node.children.size(), node.gap);
    for (const auto &child : node.children) span += child.axes[axis].size;
    return node.axes[axis].inner() - span;
}

double measured(const Object &extent, std::string_view field_name, std::string_view label)
{
    const auto read = [&]() -> const Object & {
        try { return field(extent, field_name); }
        catch (const Unsupported &) { throw std::out_of_range("record key not found"); }
    };
    const double value = as_real(read());
    if (!std::isfinite(value) || value < 0)
        raise_value(String{std::string(label) + " must be finite and nonnegative"});
    return value;
}

void fit(Work &node, int axis, const Object &measure, const Object *metrics, const Object *styled)
{
    for (auto &child : node.children) fit(child, axis, measure, metrics, styled);
    double natural = 0, minimum = 0;
    if (!node.text && node.content.get_if<Nothing>())
    {
        for (const auto &child : node.children)
        {
            const auto &data = child.axes[axis];
            natural = axis == node.main ? natural + data.size : larger(natural, data.size);
            minimum = axis == node.main ? minimum + data.floor() : larger(minimum, data.floor());
        }
        if (axis == node.main)
        {
            natural += gaps(node.children.size(), node.gap);
            minimum += gaps(node.children.size(), node.gap);
        }
    }
    else
    {
        const auto extent = [&](double width) {
            if (!node.text) return invoke(measure, {node.content, Real{width}});
            if (styled) return invoke(*styled, {*node.widget, Real{width}});
            return invoke(*metrics, {*node.text, Real{width / node.text_scale}});
        };
        const double scale = styled ? 1 : node.text_scale;
        if (node.text && styled && !as<Boolean>(field(*node.widget, "wrap")).truthy)
        {
            // The styled measurer ignores available width for unwrapped widgets.
            if (axis == 0)
            {
                const auto size = extent(infinity);
                natural = minimum = measured(size, "width", "Measured width");
                node.unwrapped_height = measured(size, "height", "Measured height");
            }
            else natural = minimum = node.unwrapped_height;
        }
        else if (axis == 0)
        {
            auto unwrapped = extent(infinity);
            auto unbreakable = extent(0);
            natural = measured(unwrapped, "width", "Measured width") * scale;
            minimum = measured(unbreakable, "width", "Measured minimum width") * scale;
        }
        else
        {
            natural = measured(extent(larger(0, node.axes[0].inner())), "height", "Measured height") * scale;
            minimum = natural;
        }
    }
    auto &data = node.axes[axis];
    data.min_content = minimum + data.padding();
    const double basis = data.kind == Fixed ? data.basis : natural + data.padding();
    data.size = clamp(basis, data.minimum, data.maximum);
}

struct Share { Axis *axis; double factor, room; };

void grow(Work &node, int axis, std::vector<Share> &shares)
{
    if (axis == node.main)
    {
        const double space = free_space(node, axis);
        const bool expanding = space > 0;
        double remaining = expanding ? space : 0 - space;
        shares.clear();
        if (remaining > 0)
            for (auto &child : node.children)
            {
                auto &data = child.axes[axis];
                if (expanding && data.kind == Grow && data.weight > 0 && data.size < data.maximum)
                    shares.push_back({&data, data.weight, data.maximum - data.size});
                if (!expanding && data.kind != Fixed && data.size > data.floor())
                    shares.push_back({&data, data.size, data.size - data.floor()});
            }
        while (remaining > 0 && !shares.empty())
        {
            double total = 0, used = 0;
            for (const auto &share : shares) total += share.factor;
            std::size_t pending = 0;
            for (auto share : shares)
            {
                const double applied = smaller(remaining * (share.factor / total), share.room);
                share.axis->size += expanding ? applied : 0 - applied;
                used += applied;
                if (applied < share.room)
                {
                    share.room -= applied;
                    shares[pending++] = share;
                }
            }
            if (pending == shares.size()) break;
            shares.resize(pending);
            remaining -= used;
        }
    }
    else
    {
        const double available = node.axes[axis].inner();
        for (auto &child : node.children)
        {
            auto &data = child.axes[axis];
            if (data.kind == Grow) data.size = clamp(available, data.minimum, data.maximum);
            if (data.kind == Fit) data.size = larger(data.floor(), smaller(data.size, available));
        }
    }
    for (auto &child : node.children) grow(child, axis, shares);
}

double offset(int alignment, double room)
{
    const double available = larger(room, 0);
    if (alignment == Center) return available / 2;
    if (alignment == End) return available;
    return 0;
}

void pack(Work &node, double start, double gap)
{
    for (auto &child : node.children)
    {
        auto &axis = child.axes[node.main];
        axis.position = start;
        start += axis.size + gap;
    }
}

void place_main(Work &node, double start, bool overridden)
{
    const auto count = node.children.size();
    if (!count) return;
    const double space = free_space(node, node.main);
    if (!overridden)
    {
        const double free = larger(0, space);
        double lead = 0, extra = 0;
        if (node.justify <= End) lead = offset(node.justify, free);
        if (node.justify == Between && count > 1) extra = free / (count - 1);
        if (node.justify == Around) { extra = free / count; lead = extra / 2; }
        if (node.justify == Evenly) { extra = free / (count + 1); lead = extra; }
        pack(node, start + lead, node.gap + extra);
        return;
    }
    if (space <= 0) { pack(node, start, node.gap); return; }

    const int fallback = node.justify <= End ? node.justify : Start;
    std::array<std::size_t, 3> sizes{};
    int bin = Start;
    for (const auto &child : node.children)
    {
        bin = std::max(bin, child.justify_self == -1 ? fallback : child.justify_self);
        ++sizes[bin];
    }
    std::array<double, 3> spans{};
    for (int i = 0; i < 3; ++i) spans[i] = gaps(sizes[i], node.gap);
    std::size_t index = 0;
    for (int i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < sizes[i]; ++j)
            spans[i] += node.children[index++].axes[node.main].size;

    const double available = node.axes[node.main].inner();
    const double low = sizes[Start] ? spans[Start] + node.gap : 0;
    const double high = (available - spans[End]) - spans[Center] - (sizes[End] ? node.gap : 0);
    const double center = clamp((available - spans[Center]) / 2, low, high);
    std::array<double, 3> cursors{start, start + center, start + (available - spans[End])};
    index = 0;
    for (int i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < sizes[i]; ++j)
        {
            auto &axis = node.children[index++].axes[node.main];
            axis.position = cursors[i];
            cursors[i] += axis.size + node.gap;
        }
}

void place_children(Work &node)
{
    const auto cross = 1 - node.main;
    const auto &transverse = node.axes[cross];
    bool overridden = false;
    for (auto &child : node.children)
    {
        auto &data = child.axes[cross];
        const int align = child.align_self == -1 ? node.align : child.align_self;
        data.position = (transverse.position + transverse.before) +
                        offset(align, transverse.inner() - data.size);
        overridden |= child.justify_self != -1;
    }
    const auto &main = node.axes[node.main];
    place_main(node, main.position + main.before, overridden);
}

Object bounds(const Work &node, const ClassRef &rect, std::optional<double> shift = {})
{
    Record result;
    result.values = {{Symbol{"x"}, Real{node.axes[0].position}},
                     {Symbol{"y"}, Real{shift ? node.axes[1].position + *shift : node.axes[1].position}},
                     {Symbol{"width"}, Real{node.axes[0].size}},
                     {Symbol{"height"}, Real{node.axes[1].size}}};
    return Struct{rect, std::move(result)};
}

Object place(Work &node, const ClassRef &rect, const ClassRef &placement)
{
    place_children(node);
    List children;
    children.items.reserve(node.children.size());
    for (auto &child : node.children) children.items.push_back(place(child, rect, placement));
    Record result;
    result.values.emplace(Symbol{"id"}, node.id);
    result.values.emplace(Symbol{"bounds"}, bounds(node, rect));
    result.values.emplace(Symbol{"children"}, std::move(children));
    return Struct{placement, std::move(result)};
}

std::string child_key(std::string_view parent, const Object &widget, std::size_t index)
{
    const auto &name = as<String>(field(widget, "name")).text;
    const auto &id = as<String>(field(widget, "id")).text;
    std::string key(parent);
    key += "/" + std::to_string(utf8::length(name)) + ":" + name;
    if (id.empty()) key += "#" + std::to_string(index);
    else key += ":" + std::to_string(utf8::length(id)) + ":" + id;
    return key;
}

Object mount(Work &node, const ClassRef &rect, const ClassRef &mounted,
             std::string key, double shift)
{
    place_children(node);
    double child_shift = shift;
    if (const auto *scroll = field(*node.widget, "scroll-offset").get_if<SharedRef>())
    {
        const double edge = node.axes[1].position + node.axes[1].size;
        double bottom = edge;
        for (const auto &child : node.children)
            bottom = larger(bottom, child.axes[1].position + child.axes[1].size);
        const auto limit = bottom - edge;
        scroll->value->update([&](Object &current) {
            if (!is_number(current)) throw Unsupported{};
            const auto value = as_real(current);
            if (value < 0) current = Int{0};
            else if (value > limit) current = Real{limit};
            child_shift -= as_real(current);
        });
    }

    List children;
    children.items.reserve(node.children.size());
    std::unordered_set<std::string> keys;
    for (std::size_t i = 0; i < node.children.size(); ++i)
    {
        auto &child = node.children[i];
        auto next = child_key(key, *child.widget, i);
        if (!as<String>(field(*child.widget, "id")).text.empty() && !keys.insert(next).second)
            raise_value(String{"Duplicate widget key " + next});
        children.items.push_back(mount(child, rect, mounted, std::move(next), child_shift));
    }
    Record result;
    result.values.emplace(Symbol{"key"}, String{std::move(key)});
    result.values.emplace(Symbol{"widget"}, *node.widget);
    result.values.emplace(Symbol{"bounds"}, bounds(node, rect, shift));
    result.values.emplace(Symbol{"children"}, std::move(children));
    return Struct{mounted, std::move(result)};
}
}

Object native_layout(const Object &root, const Object &viewport, const List &bindings)
{
    // Select the fallback before invoking any user measurement callback.
    std::optional<Work> tree;
    const auto *metrics = bindings.items.size() >= 4 ? &bindings.items[3] : nullptr;
    const auto *styled = bindings.items.size() == 5 ? &bindings.items[4] : nullptr;
    const auto &measure = bindings.items.at(0);
    try
    {
        if (!native_layout_math() || (metrics && !native_widget_measure(measure))) return Nothing{};
        const double width = dimension(number(field(viewport, "width")));
        const double height = dimension(number(field(viewport, "height")));
        const double font = dimension(number(field(viewport, "text-size")));
        const Resolve resolve{{1, width / 100, height / 100, font}, declared_class("Node"),
                              metrics ? declared_class("Widget") : ClassRef{}};
        tree.emplace(resolve.tree(root, metrics != nullptr, {{width, height}}));
    }
    catch (const Unsupported &) { return Nothing{}; }

    const auto &rect = as<ClassRef>(bindings.items.at(1));
    const auto &placement = as<ClassRef>(bindings.items.at(2));
    std::vector<Share> shares;
    for (int axis = 0; axis < 2; ++axis)
    {
        fit(*tree, axis, measure, metrics, styled);
        grow(*tree, axis, shares);
    }
    if (!metrics) return place(*tree, rect, placement);
    Record mounted;
    mounted.values.emplace(Symbol{"tree"}, mount(*tree, rect, placement, child_key("", root, 0), 0));
    mounted.values.emplace(Symbol{"hooks"}, Boolean{tree->hooks});
    return mounted;
}

bool native_mounted_has_key(const Object &root, const Object &key)
{
    const auto name = string_bytes(key);
    const auto search = [&](const auto &visit, const Object &node) -> bool {
        if (as<String>(field(node, "key")).text == name) return true;
        return std::ranges::any_of(as<List>(field(node, "children")).items, [&](const Object &child) {
            return visit(visit, child);
        });
    };
    try { return search(search, root); }
    catch (const Unsupported &) { throw std::out_of_range("invalid mounted widget tree"); }
}
}
