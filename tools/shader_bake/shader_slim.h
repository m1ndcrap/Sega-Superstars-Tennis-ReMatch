// SPIR-V optimization for FAST shader packs.
// Reuse lighting dot products (E: eye vector, L: light vector, k = 1/|E|):
// |k*E + L|^2 = 1 + 2k(E.L) + L.L; (k*E + L).N = k(E.N) + L.N; (s*A).B = s(A.B)
// Simplify clamps and binary color switches; preserve results up to rounding.
// Track local values within each block. Unsupported shaders stay unchanged.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sst::slim
{
  struct Stats
  {
    uint32_t clamps = 0, factors = 0, lengths = 0, sums = 0, switches = 0;

    uint32_t total() const
    {
      return clamps + factors + lengths + sums + switches;
    }
  };

  class Module
  {
  public:
    // False for unsupported shaders.
    bool Run(std::vector<uint8_t> &spirv, Stats *stats)
    {
      try
      {
        if (!Parse(spirv))
          return false;

        std::vector<Ins> out;
        bool in_function = false;

        for (const Ins &i : ins_)
        {
          cur_.clear();
          uint32_t r = 0;

          if (i[0] == kFunction)
            in_function = true;

          if (in_function)
          {
            Track(i);

            if (i[0] == kDot && i.size() == 5)
              r = DoDot(i);
            else if (IsExt(i) && (i[4] == kFClamp || i[4] == kNClamp) && i.size() == 8)
              r = DoClamp(i);
            else if ((i[0] == kFMul || i[0] == kVectorTimesScalar) && i.size() == 5)
              r = DoSwitch(i);
          }

          for (Ins &n : cur_)
            out.push_back(std::move(n));

          if (r)
            replaced_[i[2]] = r;
          else
            out.push_back(i);
        }

        // Adreno 619: straight shaders with 2+ lights shrink 5-18%; others may grow.
        if (replaced_.empty() || stats_.lengths < 2)
          return false;

        std::vector<uint32_t> w(header_, header_ + 5);
        w[3] = bound_;
        bool consts = false;

        auto put = [&](const Ins &i)
        {
          w.push_back(uint32_t(i.size()) << 16 | i[0]);
          w.insert(w.end(), i.begin() + 1, i.end());
        };

        for (Ins &i : out)
        {
          if (i[0] == kFunction && !consts)
          {
            consts = true;

            for (const Ins &c : added_)
              put(c);
          }

          if (consts)
            Replace(i);

          put(i);
        }

        spirv.resize(w.size() * 4);
        std::memcpy(spirv.data(), w.data(), spirv.size());

        if (stats)
          *stats = stats_;

        return true;
      }
      catch (const std::exception &)
      {
        return false; // Unexpected ID or operand
      }
    }

  private:
    using Ins = std::vector<uint32_t>; // Opcode and operands
    static constexpr int32_t kWhole = -1, kUnknown = -2;
    static constexpr uint32_t kFunctionStorage = 7;
    using Ref = std::pair<uint32_t, int32_t>; // Scalar ID or vector component
    using Refs = std::vector<Ref>;

    enum Op : uint32_t
    {
      kUndef = 1,
      kExtInstImport = 11,
      kExtInst = 12,
      kTypeBool = 20,
      kTypeFloat = 22,
      kTypeVector = 23,
      kConstant = 43,
      kConstantComposite = 44,
      kConstantNull = 46,
      kFunction = 54,
      kFunctionCall = 57,
      kVariable = 59,
      kLoad = 61,
      kStore = 62,
      kAccessChain = 65,
      kVectorShuffle = 79,
      kCompositeConstruct = 80,
      kCompositeExtract = 81,
      kCompositeInsert = 82,
      kFNegate = 127,
      kFAdd = 129,
      kFSub = 131,
      kFMul = 133,
      kVectorTimesScalar = 142,
      kDot = 148,
      kSelect = 169,
      kLoopMerge = 246,
      kLabel = 248,
    };

    enum Glsl : uint32_t
    {
      kFAbs = 4,
      kLog2 = 30,
      kSqrt = 31,
      kInverseSqrt = 32,
      kFMin = 37,
      kFClamp = 43,
      kNMin = 79,
      kNMax = 80,
      kNClamp = 81,
    };

    static constexpr uint32_t kFltMax = 0x7F7FFFFF, kFltMin = 0xFF7FFFFF, kOne = 0x3F800000, kTwo = 0x40000000;

    bool Parse(const std::vector<uint8_t> &spirv)
    {
      if (spirv.size() < 20 || spirv.size() % 4)
        return false;

      std::vector<uint32_t> w(spirv.size() / 4);
      std::memcpy(w.data(), spirv.data(), spirv.size());

      if (w[0] != 0x07230203)
        return false;

      std::copy_n(w.begin(), 5, header_);
      bound_ = w[3];

      for (size_t p = 5; p < w.size();)
      {
        const uint32_t n = w[p] >> 16;

        if (!n || p + n > w.size())
          return false;

        Ins i(w.begin() + p, w.begin() + p + n);
        i[0] &= 0xFFFF;
        p += n;
        ins_.push_back(std::move(i));
      }

      for (const Ins &i : ins_)
      {
        const uint32_t op = i[0];

        if (op == kExtInstImport)
          ext_ = i.at(1);
        else if (op == kLoopMerge)
          return false;
        else if (op == kTypeBool)
          bool_ = i.at(1);
        else if (op == kTypeFloat && i.at(2) == 32)
          float_ = i.at(1);
        else if (op == kTypeVector)
        {
          vectors_[i.at(1)] = {i.at(2), i.at(3)};

          if (i[2] == float_)
            float_vector_[i[3]] = i[1];
        }
        else if (op == kUndef || op == kConstantNull || op == kConstant || op == kConstantComposite || ((op > kFunction || op == kExtInst) && op != kStore && i.size() > 2))
        {
          defs_[i[2]] = &i;

          if (op == kConstant && i[1] == float_)
            constants_.emplace(i.at(3), i[2]);
        }
      }

      return ext_ && float_;
    }

    // Track the latest local values in this block.
    void Track(const Ins &i)
    {
      switch (i[0])
      {
      case kLabel:
      case kFunctionCall:
        stored_.clear();
        break;

      case kVariable:
        if (i.at(3) == kFunctionStorage)
          locals_.insert(i[2]);

        break;

      case kAccessChain:
        if (locals_.count(i.at(3)))
        {
          const Ins *index = i.size() == 5 ? Def(i[4]) : nullptr;
          chains_[i[2]] = {i[3], index && (*index)[0] == kConstant && index->at(3) < 4 ? int32_t((*index)[3]) : kUnknown};
        }

        break;

      case kStore:
      {
        const uint32_t to = i.at(1), value = i.at(2);

        if (locals_.count(to))
        {
          auto &s = stored_[to];
          s.fill(std::nullopt);

          if (!Def(value))
            break;

          for (uint32_t c = 0, n = Width(value); c < n && c < 4; ++c)
            s[c] = Component(value, c);
        }
        else if (const auto it = chains_.find(to); it != chains_.end())
        {
          auto &s = stored_[it->second.first];

          if (it->second.second == kUnknown || !Def(value) || IsVector(value))
            s.fill(std::nullopt);
          else
            s[size_t(it->second.second)] = Component(value, 0);
        }

        break;
      }

      case kLoad:
      {
        const uint32_t from = i.at(3);

        if (locals_.count(from))
        {
          if (const auto it = stored_.find(from); it != stored_.end())
            loaded_[i[2]] = it->second;
        }
        else if (const auto c = chains_.find(from); c != chains_.end() && c->second.second != kUnknown)
        {
          if (const auto it = stored_.find(c->second.first); it != stored_.end())
            loaded_[i[2]][0] = it->second[size_t(c->second.second)];
        }

        break;
      }

      default:
        break;
      }
    }

    const Ins *Def(uint32_t id) const
    {
      const auto it = defs_.find(id);
      return it == defs_.end() ? nullptr : it->second;
    }

    bool IsExt(const Ins &i) const
    {
      return i[0] == kExtInst && i.size() > 5 && i[3] == ext_;
    }

    bool IsVector(uint32_t id) const
    {
      const Ins *d = Def(id);
      return d && vectors_.count((*d)[1]);
    }

    uint32_t Width(uint32_t id) const
    {
      return IsVector(id) ? vectors_.at((*Def(id))[1]).second : 1;
    }

    std::optional<uint32_t> ConstantBits(const Ref &r) const
    {
      const Ins *d = r.second == kWhole ? Def(r.first) : nullptr;
      return d && (*d)[0] == kConstant && (*d)[1] == float_ ? std::optional<uint32_t>((*d)[3]) : std::nullopt;
    }

    uint32_t Emit(Ins i) // Assigns the result ID
    {
      i[2] = bound_++;
      kept_.push_back(i);
      defs_[i[2]] = &kept_.back();
      cur_.push_back(std::move(i));
      return bound_ - 1;
    }

    uint32_t Constant(uint32_t bits)
    {
      if (const auto it = constants_.find(bits); it != constants_.end())
        return it->second;

      const uint32_t id = bound_++;
      kept_.push_back({kConstant, float_, id, bits});
      defs_[id] = &kept_.back();
      added_.push_back(kept_.back());
      constants_[bits] = id;
      return id;
    }

    uint32_t Mul(uint32_t a, uint32_t b)
    {
      return Emit({kFMul, float_, 0, a, b});
    }

    uint32_t Add(uint32_t a, uint32_t b)
    {
      return Emit({kFAdd, float_, 0, a, b});
    }

    uint32_t Id(const Ref &r)
    {
      return r.second == kWhole ? r.first : Emit({kCompositeExtract, float_, 0, r.first, uint32_t(r.second)});
    }

    uint32_t Vector(const Refs &refs)
    {
      Ins i = {kCompositeConstruct, float_vector_.at(uint32_t(refs.size())), 0};

      for (const Ref &r : refs)
      {
        const uint32_t id = Id(r);
        i.push_back(id);
      }

      return Emit(std::move(i));
    }

    // Trace a vector component through shuffles to its source.
    Ref Component(uint32_t v, uint32_t c, int depth = 0) const
    {
      const Ins *d = Def(v);

      if (!d || depth > 60)
        return {v, int32_t(c)};

      const Ins &i = *d;

      if (i[0] == kLoad)
      {
        const auto it = loaded_.find(v);
        const bool vector = IsVector(v);
        const auto known = it != loaded_.end() && c < 4 ? it->second[vector ? c : 0] : std::nullopt;
        return known ? *known : vector ? Ref{v, int32_t(c)}
                                       : Ref{v, kWhole};
      }

      if (!IsVector(v))
        return i[0] == kCompositeExtract && i.size() == 5 ? Component(i[3], i[4], depth + 1) : Ref{v, kWhole};

      if (i[0] == kVectorShuffle)
      {
        const uint32_t k = i.at(5 + c);

        if (k == ~0u || !Def(i[3]) || !Def(i[4]))
          return {v, int32_t(c)};

        const uint32_t n = Width(i[3]);
        return k < n ? Component(i[3], k, depth + 1) : Component(i[4], k - n, depth + 1);
      }

      if (i[0] == kCompositeConstruct || i[0] == kConstantComposite)
      {
        uint32_t k = c;

        for (size_t n = 3; n < i.size(); ++n)
        {
          const uint32_t width = Width(i[n]);

          if (k < width)
            return Component(i[n], k, depth + 1);

          k -= width;
        }
      }

      if (i[0] == kCompositeInsert && i.size() == 6)
        return i[5] == c ? Component(i[3], 0, depth + 1) : Component(i[4], c, depth + 1);

      return {v, int32_t(c)};
    }

    Refs Components(uint32_t v) const
    {
      Refs r;

      for (uint32_t i = 0, n = Width(v); i < n; ++i)
        r.push_back(Component(v, i));

      return r;
    }

    struct Expr
    {
      char op; // '*', '+'
      Ref a, b;
    };

    std::optional<Expr> Expression(const Ref &r) const
    {
      const Ins *d = Def(r.first);

      if (!d)
        return std::nullopt;

      const Ins &i = *d;
      const uint32_t c = r.second == kWhole ? 0 : uint32_t(r.second);

      if (i[0] == kFMul || i[0] == kFAdd)
        return Expr{i[0] == kFMul ? '*' : '+', Component(i[3], c), Component(i[4], c)};

      if (i[0] == kVectorTimesScalar)
        return Expr{'*', Component(i[3], c), Component(i[4], 0)};

      return std::nullopt;
    }

    // Factor out a common scalar k.
    std::optional<std::pair<Ref, Refs>> Factor(const Refs &refs) const
    {
      std::vector<Expr> e;

      for (const Ref &r : refs)
      {
        const auto x = Expression(r);

        if (!x || x->op != '*')
          return std::nullopt;

        e.push_back(*x);
      }

      for (const Ref &k : {e[0].a, e[0].b})
      {
        if (std::all_of(e.begin(), e.end(), [&](const Expr &x)
                        { return x.a == k || x.b == k; }))
        {
          Refs rest;

          for (const Expr &x : e)
            rest.push_back(x.a == k ? x.b : x.a);

          return std::make_pair(k, rest);
        }
      }

      return std::nullopt;
    }

    // Split into k * u + w.
    std::optional<std::tuple<Ref, Refs, Refs>> Split(const Refs &refs) const
    {
      std::vector<Expr> e;

      for (const Ref &r : refs)
      {
        const auto x = Expression(r);

        if (!x || x->op != '+')
          return std::nullopt;

        e.push_back(*x);
      }

      std::vector<Ref> candidates;

      for (const Ref &side : {e[0].a, e[0].b})
      {
        if (const auto m = Expression(side); m && m->op == '*')
        {
          candidates.push_back(m->a);
          candidates.push_back(m->b);
        }
      }

      for (const Ref &k : candidates)
      {
        if (!UnitLength(k))
          continue;

        Refs u, w;

        for (const Expr &x : e)
        {
          for (const auto &[in, other] : {std::pair(x.a, x.b), std::pair(x.b, x.a)})
          {
            const auto m = Expression(in);

            if (m && m->op == '*' && (m->a == k || m->b == k))
            {
              u.push_back(m->a == k ? m->b : m->a);
              w.push_back(other);
              break;
            }
          }
        }

        if (u.size() == e.size() && NormalisedBy(k, u))
          return std::make_tuple(k, u, w);
      }

      return std::nullopt;
    }

    // Find d in k = 1 / sqrt(|d|), with optional clamp.
    std::optional<uint32_t> UnitLength(const Ref &k) const
    {
      if (k.second != kWhole)
        return std::nullopt;

      const Ins *d = Def(k.first);

      if (d && IsExt(*d) && ((*d)[4] == kFClamp || (*d)[4] == kNClamp || (*d)[4] == kNMin || (*d)[4] == kFMin))
        d = Def((*d)[5]);

      if (!d || !IsExt(*d) || (*d)[4] != kInverseSqrt)
        return std::nullopt;

      const Ins *a = Def((*d)[5]);
      const uint32_t in = a && IsExt(*a) && (*a)[4] == kFAbs ? (*a)[5] : (*d)[5];
      const Ref r = Component(in, 0);
      return !IsVector(in) && r.second == kWhole ? std::optional<uint32_t>(r.first) : std::nullopt;
    }

    // Check if k normalizes u.
    bool NormalisedBy(const Ref &k, const Refs &u) const
    {
      const auto id = UnitLength(k);
      const Ins *d = id ? Def(*id) : nullptr;

      if (!d || (*d)[0] != kDot)
        return false;

      Refs a = Components((*d)[3]), b = Components((*d)[4]), s = u;

      if (a != b)
        return false;

      std::sort(a.begin(), a.end());
      std::sort(s.begin(), s.end());
      return a == s;
    }

    uint32_t Dot(const Refs &a, const Refs &b)
    {
      // Canonicalize dot products so the driver can reuse them.
      std::vector<std::pair<Ref, Ref>> p;

      for (size_t i = 0; i < a.size(); ++i)
        p.emplace_back(a[i], b[i]);

      std::sort(p.begin(), p.end(), [](const auto &x, const auto &y)
                { return std::tuple(std::max(x.first.second, x.second.second), x.first.second, x) < std::tuple(std::max(y.first.second, y.second.second), y.first.second, y); });

      auto loaded = [&](const Ref &r)
      {
        const Ins *d = Def(r.first);
        return d && (*d)[0] == kLoad && r.second != kWhole;
      };

      Refs x, y;

      for (const auto &[l, r] : p)
      {
        x.push_back(l);
        y.push_back(r);
      }

      if (std::pair(loaded(x[0]), x) > std::pair(loaded(y[0]), y))
        std::swap(x, y);

      const uint32_t vx = Vector(x), vy = Vector(y);
      return Emit({kDot, float_, 0, vx, vy});
    }

    uint32_t DotOf(const Refs &a, const Refs &b, int depth)
    {
      const uint32_t r = Dots(a, b, depth);
      return r ? r : Dot(a, b);
    }

    // Returns 0 if no simplification is found.
    uint32_t Dots(const Refs &a, const Refs &b, int depth)
    {
      if (depth > 4 || !float_vector_.count(uint32_t(a.size())))
        return 0;

      if (a == b)
      {
        const auto s = Split(a);

        if (!s)
          return 0;

        const auto &[k, e, l] = *s;
        ++stats_.lengths;
        const uint32_t el = DotOf(e, l, depth + 1), kk = Id(k), cross = Mul(Mul(el, kk), Constant(kTwo));

        if (const auto g = Factor(l); g && NormalisedBy(g->first, g->second))
          return Add(cross, Constant(kTwo)); // Both vectors have unit length

        const uint32_t ll = Dot(l, l);
        return Add(cross, Add(ll, Constant(kOne)));
      }

      for (const auto &[x, y] : {std::pair(a, b), std::pair(b, a)})
      {
        if (const auto f = Factor(x); f && std::set<Ref>(x.begin(), x.end()).size() > 1)
        {
          ++stats_.factors;
          const uint32_t inner = DotOf(f->second, y, depth + 1), k = Id(f->first);
          return Mul(inner, k);
        }

        if (const auto s = Split(x))
        {
          const auto &[k, e, l] = *s;
          ++stats_.sums;
          const uint32_t ey = DotOf(e, y, depth + 1), ly = DotOf(l, y, depth + 1), kk = Id(k);
          return Add(Mul(ey, kk), ly);
        }
      }

      return 0;
    }

    uint32_t DoDot(const Ins &i)
    {
      if (i[1] != float_ || !IsVector(i[3]) || !IsVector(i[4]))
        return 0;

      return Dots(Components(i[3]), Components(i[4]), 0);
    }

    // Remove redundant sqrt and log2 clamp bounds.
    uint32_t DoClamp(const Ins &i)
    {
      if (i[1] != float_ || ConstantBits({i[6], kWhole}) != kFltMin || ConstantBits({i[7], kWhole}) != kFltMax)
        return 0;

      const Ins *d = Def(i[5]);
      const Ins *a = d && IsExt(*d) ? Def((*d)[5]) : nullptr;

      if (!a || !IsExt(*a) || (*a)[4] != kFAbs)
        return 0;

      const uint32_t fn = (*d)[4];

      if (fn != kInverseSqrt && fn != kSqrt && fn != kLog2)
        return 0;

      ++stats_.clamps;
      return Emit({kExtInst, float_, 0, ext_, fn == kLog2 ? kNMax : kNMin, i[5], fn == kLog2 ? i[6] : i[7]});
    }

    // Return the input of saturate(x).
    std::optional<Ref> Saturated(const Ref &r) const
    {
      const Ins *d = Def(r.first);

      if (!d || !IsExt(*d) || ((*d)[4] != kFClamp && (*d)[4] != kNClamp) || d->size() != 8)
        return std::nullopt;

      const uint32_t c = r.second == kWhole ? 0 : uint32_t(r.second);

      if (ConstantBits(Component((*d)[6], c)) != 0u || ConstantBits(Component((*d)[7], c)) != kOne)
        return std::nullopt;

      return Component((*d)[5], c);
    }

    // Move a binary switch inside the color multiply: saturate(colour * (s ? p : 0)).
    uint32_t DoSwitch(const Ins &i)
    {
      if (!IsVector(i[2]) || !float_vector_.count(Width(i[2])) || float_vector_.at(Width(i[2])) != i[1])
        return 0;

      const uint32_t n = Width(i[2]);

      for (int side = 0; side < (i[0] == kFMul ? 2 : 1); ++side)
      {
        const uint32_t x = i[3 + side], y = i[4 - side];
        const Ref s = Component(y, 0);
        bool same = true;

        for (uint32_t c = 1; c < n; ++c)
          same = same && Component(y, IsVector(y) ? c : 0) == s;

        const Ins *d = same ? Def(s.first) : nullptr;

        if (!d || (*d)[0] != kSelect || d->size() != 6)
          continue;

        const uint32_t sc = s.second == kWhole ? 0 : uint32_t(s.second);
        const auto on = ConstantBits(Component((*d)[4], sc)), off = ConstantBits(Component((*d)[5], sc));

        if (!((on == kOne && off == 0u) || (on == 0u && off == kOne)))
          continue;

        Refs inner;

        for (uint32_t c = 0; c < n; ++c)
        {
          if (const auto v = Saturated(Component(x, c)))
            inner.push_back(*v);
        }

        const auto f = inner.size() == n ? Factor(inner) : std::nullopt;

        if (!f)
          continue;

        ++stats_.switches;
        const uint32_t cond = IsVector((*d)[3]) ? Emit({kCompositeExtract, bool_, 0, (*d)[3], sc}) : (*d)[3];
        const uint32_t p = Id(f->first), zero = Constant(0);
        const uint32_t q = on == kOne ? Emit({kSelect, float_, 0, cond, p, zero}) : Emit({kSelect, float_, 0, cond, zero, p});
        const uint32_t m = Emit({kVectorTimesScalar, i[1], 0, Vector(f->second), q});
        const uint32_t lo = Vector(Refs(n, Ref{zero, kWhole})), hi = Vector(Refs(n, Ref{Constant(kOne), kWhole}));
        return Emit({kExtInst, i[1], 0, ext_, kNClamp, m, lo, hi});
      }

      return 0;
    }

    void Replace(Ins &i) const
    {
      if (i[0] <= kFunction && i[0] != kExtInst)
        return;

      const size_t literals = i[0] == kCompositeExtract ? 4 : i[0] == kVectorShuffle || i[0] == kCompositeInsert ? 5
                                                                                                                 : i.size(); // Remaining operands are literals

      for (size_t n = 1; n < std::min(literals, i.size()); ++n)
      {
        if (i[0] == kExtInst && n == 4)
          continue;

        for (auto it = replaced_.find(i[n]); it != replaced_.end(); it = replaced_.find(i[n]))
          i[n] = it->second;
      }
    }

    uint32_t header_[5] = {};
    uint32_t bound_ = 0, ext_ = 0, float_ = 0, bool_ = 0;
    std::vector<Ins> ins_, added_;
    std::deque<Ins> kept_; // Emitted instructions referenced by defs_
    std::vector<Ins> cur_; // Instructions inserted before the current one
    std::unordered_map<uint32_t, const Ins *> defs_;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> vectors_; // Type -> element type, width
    std::unordered_map<uint32_t, uint32_t> float_vector_;                 // Width -> type
    std::map<uint32_t, uint32_t> constants_;                              // Bits -> ID
    std::unordered_map<uint32_t, uint32_t> replaced_;
    using Stored = std::array<std::optional<Ref>, 4>;
    std::unordered_set<uint32_t> locals_;
    std::unordered_map<uint32_t, std::pair<uint32_t, int32_t>> chains_; // Access chain -> variable, component
    std::unordered_map<uint32_t, Stored> stored_, loaded_;              // Current values and values at load time
    Stats stats_;
  };

  inline bool Slim(std::vector<uint8_t> &spirv, Stats *stats = nullptr)
  {
    return Module().Run(spirv, stats);
  }
}