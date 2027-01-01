#include <algorithm>
#include <array>
#include <charconv>
#include <iterator>
#include <optional>
#include <utility>
#include "core/cinnabar/wgsl_shape.h"

namespace Shader::Backend::WGSL {
namespace {

struct Node;
using List = std::vector<Node>;
struct Node {
    enum class Kind { Line, Block, If, Loop };
    Kind kind;
    std::string text;
    List body, other;
    bool Is(Kind k) const {
        return kind == k;
    }
};
using Kind = Node::Kind;

bool InName(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

std::optional<unsigned> Number(std::string_view name) {
    unsigned n = 0;
    if (name.size() < 2 || name[0] != 'v') {
        return {};
    }
    const auto [end, error] = std::from_chars(name.data() + 1, name.data() + name.size(), n);
    return error == std::errc{} && end == name.data() + name.size() ? std::optional{n} : std::nullopt;
}

template <typename F>
void Names(std::string_view text, F&& f) {
    for (size_t i = 0; i < text.size();) {
        if (!InName(text[i])) {
            i++;
            continue;
        }
        size_t end = i + 1;
        while (end < text.size() && InName(text[end])) {
            end++;
        }
        if (const auto n = Number(text.substr(i, end - i))) {
            f(*n, i, end - i);
        }
        i = end;
    }
}
bool IsSet(std::string_view text, size_t after_name) {
    return text.substr(after_name).starts_with(" = ");
}
template <typename F>
void Walk(List& list, F&& f) {
    for (Node& n : list) {
        f(n);
        Walk(n.body, f);
        Walk(n.other, f);
    }
}

std::optional<std::string_view> Between(std::string_view text, std::string_view head, std::string_view tail) {
    if (text.size() < head.size() + tail.size() || !text.starts_with(head) || !text.ends_with(tail)) {
        return {};
    }
    return text.substr(head.size(), text.size() - head.size() - tail.size());
}

class Shaper {
public:
    Shaper(std::string_view text, std::vector<bool>& declared_)
        : declared{declared_}, sets(declared.size()), value(declared.size()), renamed(declared.size()), truth(declared.size()),
          made(declared.size()), set_in(declared.size()) {
        list = Parse(text);
    }

    std::string Run() {
        Elses(list);
        Copies();
        Values();
        Known(list);
        Join(list);
        std::fill(declared.begin(), declared.end(), false);
        Walk(list, [&](Node& n) { Names(n.text, [&](unsigned v, size_t, size_t) { declared[v] = !value[v]; }); });
        std::string out;
        Print(list, 1, out);
        return out;
    }

private:
    static List Parse(std::string_view& text) {
        List list;
        while (!text.empty()) {
            const size_t end = std::min(text.find('\n'), text.size());
            std::string_view line = text.substr(0, end);
            line.remove_prefix(std::min(line.find_first_not_of(' '), line.size()));
            if (line == "}" || line == "} else {") {
                return list;
            }
            text.remove_prefix(std::min(end + 1, text.size()));
            const auto close = [&] {
                const bool other = text.substr(0, text.find('\n')).ends_with("} else {");
                text.remove_prefix(std::min(text.find('\n'), text.size() - 1) + 1);
                return other;
            };
            if (line.empty()) {
                continue;
            }
            Node n{Kind::Line, std::string(line), {}, {}};
            if (line == "{" || line == "loop {") {
                n.kind = line == "{" ? Kind::Block : Kind::Loop;
                n.text.clear();
                n.body = Parse(text);
                close();
            } else if (const auto condition = Between(line, "if (", ") {")) {
                n.kind = Kind::If;
                n.text = *condition;
                n.body = Parse(text);
                if (close()) {
                    n.other = Parse(text);
                    close();
                }
            }
            list.push_back(std::move(n));
        }
        return list;
    }

    static void Print(const List& list, size_t indent, std::string& out) {
        const auto line = [&](std::string_view a, std::string_view b = {}, std::string_view c = {}) {
            out.append(indent, ' ').append(a).append(b).append(c).push_back('\n');
        };
        for (const Node& n : list) {
            if (n.Is(Kind::Line)) {
                line(n.text);
                continue;
            }
            n.Is(Kind::If) ? line("if (", n.text, ") {") : line(n.Is(Kind::Loop) ? "loop {" : "{");
            Print(n.body, indent + 1, out);
            if (!n.other.empty()) {
                line("} else {");
                Print(n.other, indent + 1, out);
            }
            line("}");
        }
    }

    void MarkSets(Node& n) {
        const auto mark = [&](Node& m) {
            Names(m.text, [&](unsigned v, size_t at, size_t length) {
                if (IsSet(m.text, at + length)) {
                    set_in[v] = stamp;
                }
            });
        };
        mark(n);
        Walk(n.body, mark);
        Walk(n.other, mark);
    }
    bool UsesMarked(std::string_view text) const {
        bool any = false;
        Names(text, [&](unsigned v, size_t, size_t) { any |= set_in[v] == stamp; });
        return any;
    }

    void Elses(List& l) {
        List out;
        for (Node& n : l) {
            if (n.Is(Kind::If) && n.other.empty() && !out.empty() && out.back().Is(Kind::If) && out.back().other.empty() &&
                Between(out.back().text, "!(", ")") == n.text) {
                stamp++;
                MarkSets(out.back());
                if (!UsesMarked(n.text)) {
                    n.other = std::move(out.back().body);
                    out.pop_back();
                }
            }
            out.push_back(std::move(n));
        }
        l = std::move(out);
        for (Node& n : l) {
            Elses(n.body);
            Elses(n.other);
        }
    }

    void Rename(std::string& text) {
        std::string out;
        size_t from = 0;
        Names(text, [&](unsigned v, size_t at, size_t length) {
            if (!renamed[v].empty()) {
                out.append(text, from, at - from).append(renamed[v]);
                from = at + length;
            }
        });
        if (from != 0) {
            text = out.append(text, from);
        }
    }

    void Copies() {
        Walk(list, [&](Node& n) {
            Names(n.text, [&](unsigned v, size_t at, size_t length) { sets[v] += IsSet(n.text, at + length); });
        });
        const auto of = [&](const Node& n) -> std::optional<std::pair<unsigned, unsigned>> {
            const size_t middle = n.text.find(" = ");
            if (!n.Is(Kind::Line) || middle == std::string::npos || !n.text.ends_with(';')) {
                return {};
            }
            const std::string_view text = n.text;
            const auto a = Number(text.substr(0, middle)), b = Number(text.substr(middle + 3, text.size() - middle - 4));
            return a && b && sets[*a] == 1 && sets[*b] == 1 ? std::optional{std::pair{*a, *b}} : std::nullopt;
        };
        std::vector<std::optional<unsigned>> same(sets.size());
        Walk(list, [&](Node& n) {
            if (const auto copy = of(n)) {
                same[copy->first] = copy->second;
            }
        });
        for (unsigned v = 0; v < same.size(); v++) {
            unsigned is = v;
            while (same[is]) {
                is = *same[is];
            }
            if (is != v) {
                renamed[v] = "v" + std::to_string(is);
            }
        }
        const auto drop = [&](auto& self, List& l) -> void {
            std::erase_if(l, [&](const Node& n) { return of(n).has_value(); });
            for (Node& n : l) {
                Rename(n.text);
                self(self, n.body);
                self(self, n.other);
            }
        };
        drop(drop, list);
    }

    void Values() {
        std::vector<bool> right(sets.size(), true);
        std::vector<bool> open;
        const auto line = [](const Node& n) -> std::optional<unsigned> {
            const size_t middle = n.text.find(" = ");
            return n.Is(Kind::Line) && middle != std::string::npos ? Number(std::string_view(n.text).substr(0, middle)) : std::nullopt;
        };
        const auto look = [&](auto& self, List& l) -> void {
            const size_t block = open.size();
            open.push_back(true);
            for (Node& n : l) {
                const auto to = line(n);
                Names(n.text, [&](unsigned v, size_t at, size_t length) {
                    if (to && at == 0) {
                        return;
                    }

                    right[v] = right[v] && !IsSet(n.text, at + length) && made[v] != 0 && open[made[v] - 1];
                });
                if (to) {
                    made[*to] = block + 1;
                }
                self(self, n.body);
                self(self, n.other);
            }
            open[block] = false;
        };
        look(look, list);
        Walk(list, [&](Node& n) {
            if (const auto to = line(n); to && right[*to] && sets[*to] == 1) {
                value[*to] = true;
                n.text.insert(0, "let ");
            }
        });
    }

    struct Condition {
        enum class Op : char { Unknown, Not, And, Or } op{};
        std::string a, b;
    };
    static bool IsConstant(std::string_view x) {
        return x == "true" || x == "false";
    }
    bool IsFixed(std::string_view x) const {
        const auto n = Number(x);
        return n ? bool(value[*n]) : IsConstant(x);
    }

    std::pair<std::string_view, bool> Base(std::string_view x) const {
        bool turned = false;
        for (auto n = Number(x); n && made_of[*n].op == Condition::Op::Not; n = Number(x)) {
            x = made_of[*n].a;
            turned = !turned;
        }
        return {x, turned};
    }
    std::optional<bool> Truth(std::string_view x) const {
        const auto [base, turned] = Base(x);
        if (IsConstant(base)) {
            return (base == "true") != turned;
        }
        const auto n = Number(base);
        return n && truth[*n] != 0 ? std::optional{(truth[*n] == 1) != turned} : std::nullopt;
    }
    void Learn(std::string_view x, bool is) {
        const auto [base, turned] = Base(x);
        const auto n = Number(base);
        if (!n || !value[*n] || truth[*n] != 0) {
            return;
        }
        is = is != turned;
        truth[*n] = is ? 1 : 2;
        learned.push_back(*n);
        const Condition& c = made_of[*n];
        if (c.op == (is ? Condition::Op::And : Condition::Op::Or)) {
            Learn(c.a, is);
            Learn(c.b, is);
        }
    }
    static Condition Read(std::string_view text) {
        using Op = Condition::Op;
        const auto simple = [](std::string_view x) { return Number(x).has_value() || IsConstant(x); };
        if (const auto x = Between(text, "(!", ")"); x && simple(*x)) {
            return {Op::Not, std::string(*x), {}};
        }
        if (const auto x = Between(text, "(", ")")) {
            for (const auto& [sign, op] : {std::pair{" && ", Op::And}, std::pair{" || ", Op::Or}}) {
                const size_t at = x->find(sign);
                if (at != std::string_view::npos && simple(x->substr(0, at)) && simple(x->substr(at + 4))) {
                    return {op, std::string(x->substr(0, at)), std::string(x->substr(at + 4))};
                }
            }
        }
        return {};
    }

    std::string Simpler(const Condition& c) const {
        using Op = Condition::Op;
        const auto word = [](bool is) { return std::string(is ? "true" : "false"); };
        const auto a = Truth(c.a);
        if (c.op == Op::Not) {
            if (a) {
                return word(!*a);
            }
            const auto n = Number(c.a);
            return n && made_of[*n].op == Op::Not && IsFixed(made_of[*n].a) ? made_of[*n].a : std::string{};
        }
        const auto b = Truth(c.b);
        const bool wins = c.op == Op::Or;
        if (a == wins || b == wins) {
            return word(wins);
        }
        if (a && b) {
            return word(!wins);
        }
        return (a || c.a == c.b) && IsFixed(c.b) ? c.b : b && IsFixed(c.a) ? c.a : std::string{};
    }

    void Known(List& l) {
        made_of.resize(sets.size());
        List out;
        const auto add = [&](auto& self, List& from) -> void {
            for (Node& n : from) {
                Rename(n.text);
                if (n.Is(Kind::If)) {
                    if (const auto is = IsFixed(n.text) ? Truth(n.text) : std::nullopt) {
                        self(self, *is ? n.body : n.other);
                        continue;
                    }
                    for (const bool is : {true, false}) {
                        const size_t before = learned.size();
                        Learn(n.text, is);
                        Known(is ? n.body : n.other);
                        for (; learned.size() > before; learned.pop_back()) {
                            truth[learned.back()] = 0;
                        }
                    }
                } else if (!n.Is(Kind::Line)) {
                    Known(n.body);
                } else if (const size_t middle = n.text.find(" = "); n.text.starts_with("let v") && middle != std::string::npos) {
                    if (const auto v = Number(std::string_view(n.text).substr(4, middle - 4))) {
                        const std::string_view text = n.text;
                        Condition c = Read(text.substr(middle + 3, text.size() - middle - 4));
                        if (c.op != Condition::Op::Unknown) {
                            if (std::string same = Simpler(c); !same.empty()) {
                                renamed[*v] = std::move(same);
                                continue;
                            }
                            if (c.op != Condition::Op::Not || IsFixed(c.a)) {
                                made_of[*v] = std::move(c);
                            }
                        }
                    }
                }
                out.push_back(std::move(n));
            }
        };
        add(add, l);
        l = std::move(out);
    }

    static bool MayMoveUp(const Node& n) {
        return n.Is(Kind::Line) && n.text.starts_with("let v") &&
               std::ranges::none_of(std::array{"buf", "atomic", "shmem", "texture", "subgroup", "dpdx", "dpdy", "fwidth", "loop_", "out_"},
                                    [&](const char* word) { return n.text.find(word) != std::string::npos; });
    }
    static bool Leaves(const List& l) {
        return !l.empty() && l.back().Is(Kind::Line) && (l.back().text == "break;" || l.back().text == "return;");
    }

    void Join(List& l) {
        List out;
        size_t marked = ~size_t{0};
        size_t movable = 0;
        for (Node& n : l) {
            size_t at = movable;
            if (n.Is(Kind::If) && Number(n.text) && IsFixed(n.text) && at > 0 && out[at - 1].Is(Kind::If) && IsFixed(out[at - 1].text)) {
                Node& first = out[--at];
                const auto [a, a_turned] = Base(first.text);
                const auto [b, b_turned] = Base(n.text);
                if (a == b && !Leaves(first.body) && !Leaves(first.other)) {
                    if (marked != at) {
                        marked = at;
                        stamp++;
                        MarkSets(first);
                    }
                    if (std::all_of(out.begin() + at + 1, out.end(), [&](const Node& m) { return !UsesMarked(m.text); })) {
                        MarkSets(n);
                        const bool same = a_turned == b_turned;
                        std::ranges::move(same ? n.body : n.other, std::back_inserter(first.body));
                        std::ranges::move(same ? n.other : n.body, std::back_inserter(first.other));
                        std::rotate(out.begin() + at, out.begin() + at + 1, out.end());
                        marked = out.size() - 1;
                        movable = out.size();
                        continue;
                    }
                }
            }
            const bool moves = MayMoveUp(n);
            out.push_back(std::move(n));
            if (!moves) {
                movable = out.size();
            }
        }
        l = std::move(out);
        for (Node& n : l) {
            Join(n.body);
            Join(n.other);
        }
    }

    List list;
    std::vector<bool>& declared;
    std::vector<unsigned> sets;
    std::vector<bool> value;
    std::vector<std::string> renamed;
    std::vector<Condition> made_of;
    std::vector<char> truth;
    std::vector<unsigned> learned;
    std::vector<size_t> made;
    std::vector<unsigned> set_in;
    unsigned stamp = 0;
};

}

std::string Shape(std::string_view body, std::vector<bool>& declared) {
    return Shaper{body, declared}.Run();
}

}
