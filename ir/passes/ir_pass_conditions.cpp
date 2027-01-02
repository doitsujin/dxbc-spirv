#include "ir_pass_conditions.h"
#include "ir_pass_remove_unused.h"

#include "../ir_utils.h"

namespace dxbc_spv::ir {

ConditionPass::ConditionPass(Builder& builder)
: m_builder(builder) {

}


ConditionPass::~ConditionPass() {

}


bool ConditionPass::run() {
  bool progress = false;

  auto iter = m_builder.getCode().first;

  while (iter != m_builder.getCode().second) {
    bool status = false;

    switch (iter->getOpCode()) {
      case OpCode::eSelect: {
        std::tie(status, iter) = handleSelect(iter);
      } break;

      case OpCode::eBAnd:
      case OpCode::eBOr: {
        std::tie(status, iter) = handleBooleanOp(iter);
      } break;

      default:
        ++iter;
    }

    progress |= status;
  }

  if (progress)
    RemoveUnusedPass::runPass(m_builder);

  return progress;
}


bool ConditionPass::runPass(Builder& builder) {
  return ConditionPass(builder).run();
}


bool ConditionPass::evaluateBooleanAnd(const Builder& builder, const Op& a, const Op& b) {
  if (a.isConstant() && b.isConstant())
    return bool(a.getOperand(0)) == bool(b.getOperand(0));

  /* av == c0 && av == c1 where c0 != c1 */
  if ((a.getOpCode() == OpCode::eIEq && b.getOpCode() == OpCode::eIEq)
   || (a.getOpCode() == OpCode::eFEq && b.getOpCode() == OpCode::eFEq)) {
    const auto& v0 = builder.getOpForOperand(a, 0);
    const auto& v1 = builder.getOpForOperand(b, 0);

    const auto& c0 = builder.getOpForOperand(a, 1);
    const auto& c1 = builder.getOpForOperand(b, 1);

    if (v0.getDef() == v1.getDef() && c0.isConstant() && c1.isConstant())
      return c0.getDef() == c1.getDef();
  }

  /* a == b && a != b */
  if ((a.getOpCode() == OpCode::eIEq && b.getOpCode() == OpCode::eINe)
   || (a.getOpCode() == OpCode::eINe && b.getOpCode() == OpCode::eIEq)
   || (a.getOpCode() == OpCode::eFEq && b.getOpCode() == OpCode::eFNe)
   || (a.getOpCode() == OpCode::eFNe && b.getOpCode() == OpCode::eFEq)) {
    const auto& a0 = builder.getOpForOperand(a, 0).getDef();
    const auto& a1 = builder.getOpForOperand(a, 1).getDef();

    const auto& b0 = builder.getOpForOperand(b, 0).getDef();
    const auto& b1 = builder.getOpForOperand(b, 1).getDef();

    if ((a0 == b0 && a1 == b1) || (a0 == b1 && a1 == b0))
      return false;
  }

  /* Unknown, assume both may be true */
  return true;
}


std::optional<bool> ConditionPass::evaluateBoolExpression(const Op& expr, size_t count, const Condition* conditions, size_t depth) {
  if (expr.getType() != ScalarType::eBool)
    return std::nullopt;

  if (expr.isConstant())
    return std::make_optional(bool(expr.getOperand(0)));

  /* Need to clear cache since each expression is evaluated with a
   * different set of conditions */
  if (!depth)
    m_boolOps.clear();

  /* Look up cached op if we have one, this helps avoid redundantly
   * evaluating expressions which we can't determine the result of,
   * or when a subexpression is used in both sides of a boolean op. */
  if (expr.getDef()) {
    auto entry = m_boolOps.find(expr.getDef());

    if (entry != m_boolOps.end())
      return entry->second;
  }

  /* Check negation first because that will generally not occur in
   * the list on its own */
  if (expr.getOpCode() == OpCode::eBNot) {
    auto value = evaluateBoolExpression(m_builder.getOpForOperand(expr, 0), count, conditions, depth + 1u);

    if (value.has_value())
      return cacheBoolExpression(expr.getDef(), std::make_optional(!value.value()));
  }

  /* Check whether we know anything about the condition itself */
  for (size_t i = 0u; i < count; i++) {
    if (conditions[i].def == expr.getDef())
      return cacheBoolExpression(expr.getDef(), std::make_optional(conditions[i].value));
  }

  /* Check whether we can infer that the condition cannot be true
   * at the same time as another */
  for (size_t i = 0u; i < count; i++) {
    if (conditions[i].value && contradicts(expr, m_builder.getOp(conditions[i].def)))
      return cacheBoolExpression(expr.getDef(), std::make_optional(false));
  }

  /* All checks below will recurse */
  if (depth >= MaxRecursionDepth)
    return std::nullopt;

  /* Recursively evaluate boolean and / or */
  if (expr.getOpCode() == OpCode::eBAnd || expr.getOpCode() == OpCode::eBOr) {
    auto check = expr.getOpCode() == OpCode::eBOr;

    auto a = evaluateBoolExpression(m_builder.getOpForOperand(expr, 0), count, conditions, depth + 1);
    auto b = evaluateBoolExpression(m_builder.getOpForOperand(expr, 1), count, conditions, depth + 1);

    if (a == std::make_optional(check) || b == std::make_optional(check))
      return cacheBoolExpression(expr.getDef(), std::make_optional(check));
  }

  /* Recursively evaluate boolean eq / ne */
  if (expr.getOpCode() == OpCode::eBEq || expr.getOpCode() == OpCode::eBNe) {
    auto check = expr.getOpCode() == OpCode::eBEq;

    auto a = evaluateBoolExpression(m_builder.getOpForOperand(expr, 0), count, conditions, depth + 1);
    auto b = evaluateBoolExpression(m_builder.getOpForOperand(expr, 1), count, conditions, depth + 1);

    if (a.has_value() && b.has_value())
      return cacheBoolExpression(expr.getDef(), std::make_optional((a == b) == check));
  }

  /* For comparisons, check whether we can evaluate the inverse.
   * Relevant to handle trivial a == 1 && a != 0 patterns. */
  static const std::array<std::pair<OpCode, OpCode>, 6> s_compareInverse = {{
    { OpCode::eIEq, OpCode::eINe },
    { OpCode::eULt, OpCode::eUGe },
    { OpCode::eULe, OpCode::eUGt },
    { OpCode::eSLt, OpCode::eSGe },
    { OpCode::eSLe, OpCode::eSGt },
    { OpCode::eFEq, OpCode::eFNe },
  }};

  for (const auto& e : s_compareInverse) {
    OpCode flippedOpCode = OpCode::eUnknown;

    if (expr.getOpCode() == e.first)
      flippedOpCode = e.second;
    else if (expr.getOpCode() == e.second)
      flippedOpCode = e.first;

    if (flippedOpCode != OpCode::eUnknown) {
      /* We know this is an end point of sorts, so
       * avoid recursing any further */
      auto flippedOp = Op(expr).setOpCode(flippedOpCode).setSsaDef(SsaDef());
      auto flippedValue = evaluateBoolExpression(flippedOp,
        count, conditions, MaxRecursionDepth);

      if (flippedValue.has_value())
        return cacheBoolExpression(expr.getDef(), std::make_optional(!flippedValue.value()));
    }
  }

  if (depth + 1u >= MaxRecursionDepth)
    return std::nullopt;

  /* Handle more complex compare patterns. If we know that the left-hand
   * expression is true, the right must also be true. If the right-hand
   * expression is false, the left-hand must therefore also be false. */
  static const std::array<std::pair<OpCode, OpCode>, 18> s_compareConclusions = {{
    { OpCode::eIEq, OpCode::eUGe },
    { OpCode::eIEq, OpCode::eULe },
    { OpCode::eULt, OpCode::eULe },
    { OpCode::eULt, OpCode::eINe },
    { OpCode::eUGt, OpCode::eUGe },
    { OpCode::eUGt, OpCode::eINe },

    { OpCode::eIEq, OpCode::eSGe },
    { OpCode::eIEq, OpCode::eSLe },
    { OpCode::eSLt, OpCode::eSLe },
    { OpCode::eSLt, OpCode::eINe },
    { OpCode::eSGt, OpCode::eSGe },
    { OpCode::eSGt, OpCode::eINe },

    { OpCode::eFEq, OpCode::eFGe },
    { OpCode::eFEq, OpCode::eFLe },
    { OpCode::eFLt, OpCode::eFLe },
    { OpCode::eFLt, OpCode::eFNe },
    { OpCode::eFGt, OpCode::eFGe },
    { OpCode::eFGt, OpCode::eFNe },
  }};

  for (const auto& e : s_compareConclusions) {
    std::pair<OpCode, bool> check(OpCode::eUnknown, false);

    if (expr.getOpCode() == e.first)
      check = std::make_pair(e.second, false);
    else if (expr.getOpCode() == e.second)
      check = std::make_pair(e.first, true);

    if (check.first != OpCode::eUnknown) {
      auto checkOp = Op(expr).setOpCode(check.first).setSsaDef(SsaDef());
      auto checkValue = evaluateBoolExpression(checkOp,
        count, conditions, MaxRecursionDepth - 1u);

      if (checkValue == std::make_optional(check.second))
        return cacheBoolExpression(expr.getDef(), checkValue);
    }
  }

  return cacheBoolExpression(expr.getDef(), std::nullopt);
}


SsaDef ConditionPass::evaluateBool(const Op& expr, size_t count, const Condition* conditions) {
  auto value = evaluateBoolExpression(expr, count, conditions, 0);

  if (value.has_value())
    return m_builder.makeConstant(value.value());

  return expr.getDef();
}


SsaDef ConditionPass::evaluateSelect(const Op& expr, size_t count, const Condition* conditions, size_t depth) {
  const auto& cond = m_builder.getOpForOperand(expr, 0);

  auto selector = evaluateBoolExpression(cond, count, conditions, 0);

  if (selector.has_value()) {
    auto value = m_builder.getOpForOperand(expr, selector.value() ? 1u : 2u);
    return evaluateOp(value, count, conditions, depth + 1u);
  }

  return expr.getDef();
}


SsaDef ConditionPass::evaluateBitOr(const Op& expr, size_t count, const Condition* conditions, size_t depth) {
  for (uint32_t i = 0u; i < expr.getFirstLiteralOperandIndex(); i++) {
    const auto& oldArg = m_builder.getOpForOperand(expr, i);
    const auto& newArg = m_builder.getOp(evaluateOp(oldArg, count, conditions, depth + 1u));

    if (newArg.isConstant() && !uint64_t(newArg.getOperand(0)))
      return m_builder.getOpForOperand(expr, i ^ 1u).getDef();
  }

  return expr.getDef();
}


SsaDef ConditionPass::evaluateOp(const Op& expr, size_t count, const Condition* conditions, size_t depth) {
  if (depth > MaxRecursionDepth)
    return expr.getDef();

  if (expr.getType() == ScalarType::eBool) {
    auto def = evaluateBool(expr, count, conditions);

    if (def != expr.getDef())
      return def;
  }

  switch (expr.getOpCode()) {
    case OpCode::eIOr:
      return evaluateBitOr(expr, count, conditions, depth);

    case OpCode::eSelect:
      return evaluateSelect(expr, count, conditions, depth);

    default:
      return expr.getDef();
  }
}


SsaDef ConditionPass::rewriteOp(const Op& base, const Op& expr, size_t count, const Condition* conditions, size_t depth) {
  if (!expr || !canOptimizeOp(expr))
    return expr.getDef();

  auto def = evaluateOp(expr, count, conditions, depth);

  if (def != expr.getDef())
    return def;

  if (!isOnlyUse(m_builder, expr.getDef(), base.getDef()) || depth > MaxRecursionDepth)
    return expr.getDef();

  if (expr.isDeclarative() || expr.getOpCode() == OpCode::ePhi)
    return expr.getDef();

  /* Recursively rewrite operands */
  bool progress = false;

  Op newOp = expr;

  for (uint32_t i = 0u; i < expr.getFirstLiteralOperandIndex(); i++) {
    const auto& oldArg = m_builder.getOpForOperand(expr, i);
    const auto& newArg = m_builder.getOp(rewriteOp(expr, oldArg, count, conditions, depth));

    if (oldArg.getDef() != newArg.getDef()) {
      newOp.setOperand(i, newArg.getDef());
      progress = true;
    }
  }

  if (progress)
    return m_builder.addAfter(expr.getDef(), std::move(newOp));

  return expr.getDef();
}


std::pair<bool, Builder::iterator> ConditionPass::handleSelect(Builder::iterator op) {
  auto newOp = *op;

  bool progress = false;

  /* Rewrite operands with the the assumption that the selector
   * is true on the left side and false on the right side. */
  const auto& selector = m_builder.getOpForOperand(*op, 0);

  for (uint32_t i = 1u; i < 3u; i++) {
    auto cond = makeCondition(selector, i == 1u);

    const auto& oldArg = m_builder.getOpForOperand(*op, i);
    const auto& newArg = m_builder.getOp(rewriteOp(*op, oldArg, 1, &cond, 0));

    if (newArg.getDef() != oldArg.getDef()) {
      newOp.setOperand(i, newArg.getDef());
      progress = true;
    }
  }

  if (progress)
    m_builder.rewriteOp(op->getDef(), std::move(newOp));

  return std::make_pair(progress, ++op);
}


std::pair<bool, Builder::iterator> ConditionPass::handleBooleanOp(Builder::iterator op) {
  bool progress = false;

  Op newOp = *op;

  for (uint32_t i = 0u; i < 2u; i++) {
    /* Gather conditions from the other operand as already rewritten in
     * newOp, not from the original instruction. Otherwise both operands
     * get simplified based on each other's original value, and duplicate
     * conditions such as:
     *  a = (x != 0)
     *  b = (x != 0)
     *  result = a && b
     * would be optimized to `result = true`.
     */
    const auto& a = m_builder.getOpForOperand(newOp, i);
    const auto& b = m_builder.getOpForOperand(newOp, i ^ 1);

    small_vector<Condition, 256> conditions;

    small_vector<SsaDef, 64> stack;
    stack.push_back(b.getDef());

    while (!stack.empty()) {
      const auto& next = m_builder.getOp(stack.back());
      stack.pop_back();

      /* For BAnd, if the condition is false, the entire expression evaluates to
       * false, so we can fold it to true in all other subexpressions. Similarly,
       * for BOr, if any give condition is true, the expression evaluates to true,
       * and any other subexpression will only affect the result if the condition
       * itself is false. */
      conditions.push_back(makeCondition(next, op->getOpCode() == OpCode::eBAnd));

      if (next.getOpCode() == op->getOpCode()) {
        stack.push_back(m_builder.getOpForOperand(next, 0).getDef());
        stack.push_back(m_builder.getOpForOperand(next, 1).getDef());
      }
    }

    auto aDef = rewriteOp(*op, a, conditions.size(), conditions.data(), 0);

    if (aDef != a.getDef()) {
      newOp.setOperand(i, aDef);
      progress = true;
    }
  }

  if (progress) {
    m_builder.rewriteOp(op->getDef(), std::move(newOp));
    return std::make_pair(true, ++op);
  }

  return resolveRangeCompare(op);
}




std::pair<bool, Builder::iterator> ConditionPass::resolveRangeCompare(Builder::iterator op) {
  if (op->getOpCode() != OpCode::eBOr)
    return std::make_pair(false, ++op);

  /* Resolves integer compare chains such as:
   * - a == 1 || a == 2 || ... || a == n => a >= 1 && a <= n
   * - a <= 3 || a == 4 => a <= 4
   * - a >= 6 || a == 5 => a >= 5
   * - (a >= 1 && a <= 2) || a == 3 => (a >= 1 && a <= 3) */
  small_vector<CompareRange, 256> compareRanges;

  small_vector<SsaDef, 64> stack;
  stack.push_back(op->getDef());

  bool hasValidRange = false;

  while (!stack.empty()) {
    const auto& op = m_builder.getOp(stack.back());
    stack.pop_back();

    if (op.getOpCode() == OpCode::eBOr) {
      for (uint32_t i = 0u; i < op.getFirstLiteralOperandIndex(); i++) {
        const auto& arg = m_builder.getOpForOperand(op, i);

        if (isOnlyUse(m_builder, arg.getDef(), op.getDef())) {
          stack.push_back(arg.getDef());
        } else {
          auto range = makeCompareRange(arg);
          range.isOnlyUse = false;
          compareRanges.push_back(range);

          hasValidRange |= range.isValid();
        }
      }
    } else {
      auto range = makeCompareRange(op);
      range.isOnlyUse = m_builder.getUseCount(op.getDef()) == 1;
      compareRanges.push_back(range);

      hasValidRange |= range.isValid();
    }
  }

  if (!hasValidRange || compareRanges.size() <= 1u)
    return std::make_pair(false, ++op);

  /* Sort ranges in such a way that we can trivially merge them */
  std::sort(compareRanges.begin(), compareRanges.end(),
    [] (const CompareRange& a, const CompareRange& b) {
      if (a.def != b.def)
        return a.def < b.def;

      return a.min < b.min;
    });

  /* Check whether we can compare any ranges. If not, we need to
   * exit immediately to not incorrectly report progress. */
  bool canMergeRanges = false;

  for (size_t i = 1u; i < compareRanges.size(); i++) {
    auto range = compareRanges[i].merge(compareRanges[i - 1]);

    if (range && range->isValid()) {
      /* Only merge if we can actually save some instructions. Boolean
       * or is most likely cheap anyway, so reuse that if possible. */
      if (range->max - range->min >= uint64_t(3u) || range->isOnlyUse) {
        canMergeRanges = true;
        break;
      }
    }
  }

  if (!canMergeRanges)
    return std::make_pair(false, ++op);

  /* Compact adjacent ranges and emit range checks. */
  SsaDef def = {};

  while (!compareRanges.empty()) {
    auto curr = compareRanges.back();
    compareRanges.pop_back();

    auto cond = curr.def;

    if (curr.isValid()) {
      while (!compareRanges.empty()) {
        auto next = compareRanges.back();
        auto merged = curr.merge(next);

        if (!merged.has_value())
          break;

        curr = merged.value();
        compareRanges.pop_back();
      }

      const auto& type = m_builder.getOp(curr.def).getType().getBaseType(0u);

      if (curr.min == curr.max) {
        cond = m_builder.addBefore(op->getDef(), Op::IEq(ScalarType::eBool,
          curr.def, makeTypedConstant(m_builder, type, curr.min)));
      } else {
        uint64_t maxVal = (uint64_t(2u) << (bitWidth(type.getBaseType()) - 1u)) - 1u;

        auto ge = (curr.min > 0)
          ? m_builder.addBefore(op->getDef(), Op::UGe(ScalarType::eBool, curr.def, makeTypedConstant(m_builder, type, curr.min)))
          : m_builder.makeConstant(true);

        auto le = (curr.max < maxVal)
          ? m_builder.addBefore(op->getDef(), Op::ULt(ScalarType::eBool, curr.def, makeTypedConstant(m_builder, type, curr.max + 1u)))
          : m_builder.makeConstant(true);

        cond = m_builder.addBefore(op->getDef(), Op::BAnd(ScalarType::eBool, ge, le));
      }
    }

    def = (!def) ? cond : m_builder.addBefore(op->getDef(),
      Op::BOr(ScalarType::eBool, def, cond));
  }

  auto next = rewriteDef(op->getDef(), def);
  return std::make_pair(true, m_builder.iter(next));
}


ConditionPass::CompareRange ConditionPass::makeCompareRange(const Op& op) const {
  CompareRange result = {};
  result.def = op.getDef();

  switch (op.getOpCode()) {
    case OpCode::eIEq:
    case OpCode::eULt:
    case OpCode::eULe:
    case OpCode::eUGt:
    case OpCode::eUGe: {
      const auto& a = m_builder.getOpForOperand(op, 0u);
      const auto& b = m_builder.getOpForOperand(op, 1u);

      if (!b.isConstant() || !b.getType().getBaseType(0u).isUnsignedIntType())
        return result;

      auto value = uint64_t(b.getOperand(0u));
      result.def = a.getDef();

      if (op.getOpCode() == OpCode::eIEq) {
        result.min = value;
        result.max = value;
      } else if (op.getOpCode() == OpCode::eULt || op.getOpCode() == OpCode::eULe) {
        result.min = 0;
        result.max = value - (op.getOpCode() == OpCode::eULt ? 1u : 0u);
      } else if (op.getOpCode() == OpCode::eUGt || op.getOpCode() == OpCode::eUGe) {
        result.min = value + (op.getOpCode() == OpCode::eUGt ? 1u : 0u);
        result.max = -1;
      }

      return result;
    }

    case OpCode::eBAnd: {
      auto a = makeCompareRange(m_builder.getOpForOperand(op, 0u));
      auto b = makeCompareRange(m_builder.getOpForOperand(op, 1u));

      if (a.def != b.def)
        return result;

      auto min = std::max(a.min, b.min);
      auto max = std::min(a.max, b.max);

      if (min > max)
        return result;

      result.def = a.def;
      result.min = min;
      result.max = max;
      return result;
    }

    default:
      return result;
  }
}


std::optional<bool> ConditionPass::cacheBoolExpression(SsaDef def, std::optional<bool> result) {
  if (!def)
    return result;

  auto feedback = m_boolOps.emplace(def, result);
  dxbc_spv_assert(feedback.second);
  return feedback.first->second;
}


SsaDef ConditionPass::rewriteDef(SsaDef oldDef, SsaDef newDef) {
  m_boolOps.erase(oldDef);
  return m_builder.rewriteDef(oldDef, newDef);
}


ConditionPass::Condition ConditionPass::makeCondition(const Op& cond, bool value) const {
  if (cond.getOpCode() == OpCode::eBNot)
    return Condition { m_builder.getOpForOperand(cond, 0).getDef(), !value };
  else
    return Condition { cond.getDef(), value };
}


bool ConditionPass::contradicts(const Op& a, const Op& b) const {
  return !evaluateBooleanAnd(m_builder, a, b);
}


bool ConditionPass::canOptimizeOp(const Op& op) const {
  switch (op.getOpCode()) {
    /* Declarations that we can't do anything with */
    case OpCode::eDclSpecConstant:
    case OpCode::eConstant:
    case OpCode::eUndef:
    case OpCode::eDclInput:
    case OpCode::eDclInputBuiltIn:
    case OpCode::eDclOutput:
    case OpCode::eDclOutputBuiltIn:
    case OpCode::eDclPushData:
    case OpCode::eDclSampler:
    case OpCode::eDclCbv:
    case OpCode::eDclSrv:
    case OpCode::eDclUav:
    case OpCode::eDclUavCounter:
    case OpCode::eDclLds:
    case OpCode::eDclScratch:
    case OpCode::eDclParam:
    case OpCode::eDclXfb:
    case OpCode::eDclInputTarget:
      return false;

    /* Arithmetic ops */
    case OpCode::eConvertFtoF:
    case OpCode::eConvertFtoI:
    case OpCode::eConvertItoF:
    case OpCode::eConvertItoI:
    case OpCode::eConvertF32toPackedF16:
    case OpCode::eConvertPackedF16toF32:
    case OpCode::eCast:
    case OpCode::eConsumeAs:
    case OpCode::eCompositeExtract:
    case OpCode::eCompositeConstruct:
    case OpCode::eCheckSparseAccess:
    case OpCode::ePushDataLoad:
    case OpCode::eInputTargetLoad:
    case OpCode::eInputLoad:
    case OpCode::eDescriptorLoad:
    case OpCode::eBufferQuerySize:
    case OpCode::eConstantLoad:
    case OpCode::ePointer:
    case OpCode::eInterpolateAtCentroid:
    case OpCode::eInterpolateAtSample:
    case OpCode::eInterpolateAtOffset:
    case OpCode::eFEq:
    case OpCode::eFNe:
    case OpCode::eFLt:
    case OpCode::eFLe:
    case OpCode::eFGt:
    case OpCode::eFGe:
    case OpCode::eFIsNan:
    case OpCode::eIEq:
    case OpCode::eINe:
    case OpCode::eSLt:
    case OpCode::eSLe:
    case OpCode::eSGt:
    case OpCode::eSGe:
    case OpCode::eULt:
    case OpCode::eULe:
    case OpCode::eUGt:
    case OpCode::eUGe:
    case OpCode::eBAnd:
    case OpCode::eBOr:
    case OpCode::eBEq:
    case OpCode::eBNe:
    case OpCode::eBNot:
    case OpCode::eSelect:
    case OpCode::eFAbs:
    case OpCode::eFNeg:
    case OpCode::eFAdd:
    case OpCode::eFSub:
    case OpCode::eFMul:
    case OpCode::eFMulLegacy:
    case OpCode::eFMad:
    case OpCode::eFMadLegacy:
    case OpCode::eFDiv:
    case OpCode::eFRcp:
    case OpCode::eFSqrt:
    case OpCode::eFRsq:
    case OpCode::eFExp2:
    case OpCode::eFLog2:
    case OpCode::eFLog2Legacy:
    case OpCode::eFFract:
    case OpCode::eFRound:
    case OpCode::eFMin:
    case OpCode::eFMax:
    case OpCode::eFDot:
    case OpCode::eFDotLegacy:
    case OpCode::eFDotAdd:
    case OpCode::eFDotAddLegacy:
    case OpCode::eFClamp:
    case OpCode::eFSin:
    case OpCode::eFCos:
    case OpCode::eFPow:
    case OpCode::eFPowLegacy:
    case OpCode::eFSgn:
    case OpCode::eIAnd:
    case OpCode::eIOr:
    case OpCode::eIXor:
    case OpCode::eINot:
    case OpCode::eIBitInsert:
    case OpCode::eUBitExtract:
    case OpCode::eSBitExtract:
    case OpCode::eIShl:
    case OpCode::eSShr:
    case OpCode::eUShr:
    case OpCode::eIBitCount:
    case OpCode::eIBitReverse:
    case OpCode::eIFindLsb:
    case OpCode::eSFindMsb:
    case OpCode::eUFindMsb:
    case OpCode::eIAdd:
    case OpCode::eIAddCarry:
    case OpCode::eISub:
    case OpCode::eISubBorrow:
    case OpCode::eIAbs:
    case OpCode::eINeg:
    case OpCode::eIMul:
    case OpCode::eSMulExtended:
    case OpCode::eUMulExtended:
    case OpCode::eUDiv:
    case OpCode::eUMod:
    case OpCode::eSMin:
    case OpCode::eSMax:
    case OpCode::eSClamp:
    case OpCode::eUMin:
    case OpCode::eUMax:
    case OpCode::eUClamp:
    case OpCode::eUMSad:
    case OpCode::eEvalIsSame:
      return true;

    case OpCode::eBufferLoad: {
      /* Assume the order matters for UAV */
      const auto& descriptorOp = m_builder.getOpForOperand(op, 0u);
      return descriptorOp.getType() != ScalarType::eUav;
    }

    /* Ops that may be sensitive to control flow */
    case OpCode::ePhi:
    case OpCode::eDerivX:
    case OpCode::eDerivY:
    case OpCode::eFunctionCall:
      return false;

    /* Don't bother with images, implicit derivatives would be a problem
     * and there's not much we can reasonably optimize here anyway. */
    case OpCode::eImageLoad:
    case OpCode::eImageSample:
    case OpCode::eImageComputeLod:
    case OpCode::eImageQuerySize:
    case OpCode::eImageQueryMips:
    case OpCode::eImageQuerySamples:
    case OpCode::eImageGather:
      return false;

    /* Instructions with observable side effects */
    case OpCode::eBarrier:
    case OpCode::eScratchLoad:
    case OpCode::eScratchStore:
    case OpCode::eLdsLoad:
    case OpCode::eLdsStore:
    case OpCode::eOutputLoad:
    case OpCode::eOutputStore:
    case OpCode::eBufferStore:
    case OpCode::eMemoryLoad:
    case OpCode::eMemoryStore:
    case OpCode::eLdsAtomic:
    case OpCode::eBufferAtomic:
    case OpCode::eImageAtomic:
    case OpCode::eCounterAtomic:
    case OpCode::eMemoryAtomic:
    case OpCode::eImageStore:
    case OpCode::eEmitVertex:
    case OpCode::eEmitPrimitive:
    case OpCode::eDemote:
    case OpCode::eRovScopedLockBegin:
    case OpCode::eRovScopedLockEnd:
      return false;

    /* Need to ignore this too since it hits function
     * declarations, also nothing to optimize here. */
    case OpCode::eParamLoad:
      return false;

    /* Optimization barrier */
    case OpCode::eDrain:
      return false;

    /* Ops that we shouldn't reach */
    case OpCode::eUnknown:
    case OpCode::eLastDeclarative:
    case OpCode::eFunction:
    case OpCode::eFunctionEnd:
    case OpCode::eLabel:
    case OpCode::eBranch:
    case OpCode::eBranchConditional:
    case OpCode::eSwitch:
    case OpCode::eUnreachable:
    case OpCode::eReturn:
    case OpCode::eEntryPoint:
    case OpCode::eSemantic:
    case OpCode::eDclTmp:
    case OpCode::eDebugName:
    case OpCode::eDebugMemberName:
    case OpCode::eSetCsWorkgroupSize:
    case OpCode::eSetGsInstances:
    case OpCode::eSetGsInputPrimitive:
    case OpCode::eSetGsOutputVertices:
    case OpCode::eSetGsOutputPrimitive:
    case OpCode::eSetPsEarlyFragmentTest:
    case OpCode::eSetPsDepthGreaterEqual:
    case OpCode::eSetPsDepthLessEqual:
    case OpCode::eSetTessPrimitive:
    case OpCode::eSetTessDomain:
    case OpCode::eSetTessControlPoints:
    case OpCode::eSetFpMode:
    case OpCode::eScopedIf:
    case OpCode::eScopedElse:
    case OpCode::eScopedEndIf:
    case OpCode::eScopedLoop:
    case OpCode::eScopedLoopBreak:
    case OpCode::eScopedLoopContinue:
    case OpCode::eScopedEndLoop:
    case OpCode::eScopedSwitch:
    case OpCode::eScopedSwitchCase:
    case OpCode::eScopedSwitchDefault:
    case OpCode::eScopedSwitchBreak:
    case OpCode::eScopedEndSwitch:
    case OpCode::eTmpLoad:
    case OpCode::eTmpStore:
    case OpCode::Count:
      break;
  }

  dxbc_spv_unreachable();
  return false;
}


bool ConditionPass::CompareRange::isValid() const {
  return min <= max;
}


std::optional<ConditionPass::CompareRange> ConditionPass::CompareRange::merge(const CompareRange& other) const {
  /* Need to be careful to avoid overflows here */
  if ((def == other.def)
   && ((other.min > max && other.min == max + 1u)
    || (min > other.max && min == other.max + 1u))) {
    CompareRange result = {};
    result.def = def;
    result.min = std::min(min, other.min);
    result.max = std::max(max, other.max);
    result.isOnlyUse = isOnlyUse || other.isOnlyUse;
    return std::make_optional(result);
  } else {
    return std::nullopt;
  }
}

}
