// Marks specular highlights and reflections in translated pixel shaders.
// Highlights use exp2; additive cube map reflections can be disabled.
// Cube maps providing the base color (chrome, skies) are preserved.

#pragma once

#include <cctype>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sst::xenos::shine
{
  struct Operand
  {
    std::string_view name; // Register or variable name
    std::string_view swizzle;
    size_t begin = 0;
  };

  inline bool Word(char c) { return std::isalnum(uint8_t(c)) || c == '_'; }

  inline std::vector<Operand> Operands(std::string_view e)
  {
    std::vector<Operand> out;

    for (size_t i = 0; i < e.size();)
    {
      if (!Word(e[i]) || (i && Word(e[i - 1])))
      {
        ++i;
        continue;
      }

      const size_t begin = i;

      while (i < e.size() && Word(e[i]))
        ++i;

      Operand o{e.substr(begin, i - begin), {}, begin};

      if (std::isdigit(uint8_t(o.name[0])))
        continue;

      if (i < e.size() && e[i] == '(' && o.name.starts_with("g_")) // Indexed constant
      {
        while (i < e.size() && e[i] != ')')
          ++i;

        i += i < e.size();
      }

      if (i + 1 < e.size() && e[i] == '.' && std::isalpha(uint8_t(e[i + 1])))
      {
        const size_t s = ++i;

        while (i < e.size() && Word(e[i]))
          ++i;

        o.swizzle = e.substr(s, i - s);
      }

      out.push_back(o);
    }

    return out;
  }

  // Extract the target, mask and expression
  inline bool Assignment(std::string_view line, std::string_view &target, std::string_view &mask, std::string_view &e)
  {
    size_t i = 0;

    while (i < line.size() && std::isspace(uint8_t(line[i])))
      ++i;

    const size_t t = i;

    while (i < line.size() && Word(line[i]))
      ++i;

    target = line.substr(t, i - t);
    mask = {};

    if (i < line.size() && line[i] == '.')
    {
      const size_t s = ++i;

      while (i < line.size() && Word(line[i]))
        ++i;

      mask = line.substr(s, i - s);
    }

    if (target.empty() || line.substr(i, 3) != " = " || line.back() != ';')
      return false;

    e = line.substr(i + 3, line.size() - i - 4);
    return true;
  }

  // Check if the fetched value is added to another color, excluding fog
  inline bool Added(const std::vector<std::string_view> &lines, size_t at)
  {
    using Component = std::pair<std::string_view, char>;
    std::set<Component> held;
    std::string_view target, mask, e;

    auto components = [](std::string_view name, std::string_view m)
    { return !m.empty() ? m : name == "ps" ? std::string_view("x")
                                           : std::string_view("xyzw"); };

    if (!Assignment(lines[at], target, mask, e))
      return false;

    for (char c : components(target, mask))
      held.insert({target, c});

    for (size_t i = at + 1; i < lines.size() && !held.empty(); ++i)
    {
      if (!Assignment(lines[i], target, mask, e))
        continue;

      bool uses = false;
      std::vector<std::pair<size_t, bool>> found; // Operand position and dependency

      for (const Operand &o : Operands(e))
      {
        const bool value = o.name == "ps" || (o.name[0] == 'r' && o.name.size() > 1 && std::isdigit(uint8_t(o.name[1])));
        bool ours = false;

        if (value)
          for (char c : components(o.name, o.swizzle))
            ours = ours || held.count({o.name, c});

        uses = uses || ours;
        found.push_back({o.begin, ours});
      }

      if (uses)
      {
        // Find the top-level addition.
        size_t plus = std::string_view::npos;
        int depth = 0;

        for (size_t k = 0; k + 2 < e.size(); ++k)
        {
          depth += e[k] == '(';
          depth -= e[k] == ')';

          if (depth == 0 && e.substr(k, 3) == " + ")
            plus = k;
        }

        if (plus != std::string_view::npos)
        {
          bool left = false, right = false;

          for (const auto &[where, ours] : found)
            (where < plus ? left : right) |= ours;

          const bool fog = e.find("g_fog_colour") != std::string_view::npos || (left && e[0] == '-') || (right && e[plus + 3] == '-');

          if (left != right && !fog)
            return true;
        }

        if (target.starts_with("oC"))
          return false;

        for (char c : components(target, mask))
          held.insert({target, c});
      }
      else
      {
        for (char c : components(target, mask))
          held.erase({target, c});
      }
    }

    return false;
  }

  struct Count
  {
    uint32_t highlights = 0, reflections = 0, kept = 0;
  };

  // Mark highlights and reflections. Returns true if modified
  inline bool Mark(std::string &hlsl, Count *count = nullptr)
  {
    const size_t body = hlsl.rfind("float ps = 0.0;");

    if (body == std::string::npos || (hlsl.find("g_eyeLocal", 0) == std::string::npos && hlsl.find("g_eyeWorld") == std::string::npos))
      return false;

    const std::string_view text = std::string_view(hlsl).substr(body);
    std::vector<std::string_view> lines;

    for (size_t i = 0; i < text.size();)
    {
      const size_t end = std::min(text.find('\n', i), text.size());
      std::string_view line = text.substr(i, end - i);

      if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);

      lines.push_back(line);
      i = end + 1;
    }

    Count n;
    std::vector<uint8_t> marks(lines.size(), 0); // 1: highlight, 2: reflection
    std::string out = hlsl.substr(0, body);
    out.reserve(hlsl.size() + 512);

    for (size_t i = 0; i < lines.size(); ++i)
    {
      std::string_view target, mask, e;

      if (!Assignment(lines[i], target, mask, e))
        continue;

      if (e.starts_with("exp2(") || e.starts_with("saturate(exp2("))
      {
        marks[i] = 1, ++n.highlights;
      }
      else if (e.starts_with("tfetchCube("))
      {
        marks[i] = Added(lines, i) ? 2 : 0;
        ++(marks[i] ? n.reflections : n.kept);
      }
    }

    // FLAT disables shine; SOFT removes reflections and halves glossy highlights
    for (size_t i = 0; i < lines.size(); ++i)
    {
      const std::string_view line = lines[i];
      std::string_view target, mask, e;

      if (marks[i] && Assignment(line, target, mask, e))
      {
        out.append(line.substr(0, line.size() - 1 - e.size()));
        out.append(marks[i] == 2 ? "sstReflect(" : n.reflections ? "sstGloss("
                                                                 : "sstShine(")
            .append(e)
            .append(");");
      }
      else
      {
        out.append(line);
      }

      if (i + 1 < lines.size())
        out.push_back('\n');
    }

    if (count)
      *count = n;

    if (!n.highlights && !n.reflections)
      return false;

    hlsl = std::move(out);
    return true;
  }
}