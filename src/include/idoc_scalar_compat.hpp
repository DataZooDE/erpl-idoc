#pragma once

// Scalar-function bind across DuckDB 1.4 / 1.5 and 2.0, detected by shape, not by version
// (the duckdb-compat way; these belong there and move once a second extension needs them).
//
//   1.x:  bind_scalar_function_t = unique_ptr<FunctionData> (*)(ClientContext &, ScalarFunction &,
//                                                              vector<unique_ptr<Expression>> &)
//         Expression::return_type and BoundFunctionExpression::bind_info are public fields.
//   2.0:  bind_scalar_function_t = unique_ptr<FunctionData> (*)(BindScalarFunctionInput &)
//         they are reached through GetReturnType() / BindInfo().
//
// An extension writes its bind once as
//   unique_ptr<FunctionData> Bind(ClientContext &, vector<unique_ptr<Expression>> &, LogicalType &return_type)
// (return_type starts as the declared one; assign it to change it) and registers
// idoc_compat::ScalarBind<Bind>().

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <type_traits>

namespace idoc_compat {

using UnifiedScalarBind = duckdb::unique_ptr<duckdb::FunctionData> (*)(
    duckdb::ClientContext &, duckdb::vector<duckdb::unique_ptr<duckdb::Expression>> &, duckdb::LogicalType &);

namespace detail {

template <class E>
auto ExprType(const E &e, int) -> decltype(e.GetReturnType()) {
	return e.GetReturnType();
}
template <class E>
auto ExprType(const E &e, long) -> decltype((e.return_type)) {
	return e.return_type;
}

template <class E>
auto BindInfo(const E &e, int) -> decltype(e.BindInfo().get()) {
	return e.BindInfo().get();
}
template <class E>
auto BindInfo(const E &e, long) -> decltype(e.bind_info.get()) {
	return e.bind_info.get();
}

template <class F>
auto GetType(F &f, int) -> decltype(f.GetReturnType()) {
	return f.GetReturnType();
}
template <class F>
auto GetType(F &f, long) -> decltype((f.return_type)) {
	return f.return_type;
}
template <class F>
auto SetType(F &f, duckdb::LogicalType t, int) -> decltype(f.SetReturnType(t), void()) {
	f.SetReturnType(std::move(t));
}
template <class F>
auto SetType(F &f, duckdb::LogicalType t, long) -> decltype(f.return_type = t, void()) {
	f.return_type = std::move(t);
}

// 1.x: three arguments.
template <UnifiedScalarBind BIND>
duckdb::unique_ptr<duckdb::FunctionData> BindClassic(duckdb::ClientContext &context, duckdb::ScalarFunction &fun,
                                                    duckdb::vector<duckdb::unique_ptr<duckdb::Expression>> &args) {
	duckdb::LogicalType type = GetType(fun, 0);
	auto result = BIND(context, args, type);
	SetType(fun, type, 0);
	return result;
}

// 2.0: one input object. INPUT is only named through the template, so 1.x never sees it.
template <UnifiedScalarBind BIND, class INPUT>
duckdb::unique_ptr<duckdb::FunctionData> BindInput(INPUT &input) {
	auto &fun = input.GetBoundFunction();
	duckdb::LogicalType type = GetType(fun, 0);
	auto result = BIND(input.GetClientContext(), input.GetArguments(), type);
	SetType(fun, type, 0);
	return result;
}

template <UnifiedScalarBind BIND, class FN>
struct Select;
template <UnifiedScalarBind BIND, class R, class A1, class A2, class A3>
struct Select<BIND, R (*)(A1, A2, A3)> {
	static R (*Get())(A1, A2, A3) {
		return &BindClassic<BIND>;
	}
};
template <UnifiedScalarBind BIND, class R, class A1>
struct Select<BIND, R (*)(A1)> {
	static R (*Get())(A1) {
		return &BindInput<BIND, typename std::remove_reference<A1>::type>;
	}
};

} // namespace detail

//! The bind pointer this DuckDB line expects, wrapping the unified bind BIND.
template <UnifiedScalarBind BIND>
duckdb::bind_scalar_function_t ScalarBind() {
	return detail::Select<BIND, duckdb::bind_scalar_function_t>::Get();
}

//! An expression's type (Expression::return_type / GetReturnType()).
inline const duckdb::LogicalType &ExpressionType(const duckdb::Expression &e) {
	return detail::ExprType(e, 0);
}

//! The bind data of the function an ExpressionState executes.
inline duckdb::FunctionData *BindData(duckdb::ExpressionState &state) {
	return detail::BindInfo(state.expr.Cast<duckdb::BoundFunctionExpression>(), 0);
}

} // namespace idoc_compat
