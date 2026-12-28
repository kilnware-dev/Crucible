#pragma once

#include "frontend/ast/decl/declaration.hpp"
#include "frontend/ast/decl/class.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/meta.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/new.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/lambda.hpp"
#include "frontend/ast/expr/associated_block.hpp"
#include "frontend/ast/expr/initializer_list.hpp"
#include "frontend/ast/stmt/statement.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "frontend/ast/stmt/conditional.hpp"
#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/loop_control.hpp"
#include "frontend/ast/stmt/meta_iteration.hpp"
#include "core/typed_pool.hpp"

namespace frontend::ast {

using ExpressionStorage = core::TypedPool<Expression, expr::Integer, expr::Reference, expr::Call,
                                    expr::Binary, expr::Conversion, expr::String, expr::Boolean, expr::Nullptr,
                                    expr::MemberAccess, expr::Subscript, expr::CountOf, expr::SizeOf, expr::AlignOf, expr::New, expr::Unary,
                                    expr::ResultDispatch, expr::Lambda, expr::AssociatedBlock, expr::InitializerList, expr::LiteralInvocation, expr::MetaIntrinsic>;

using StatementStorage = core::TypedPool<Statement, stmt::Return, stmt::Block, stmt::Expression, stmt::Declaration,
                                         stmt::Conditional, stmt::For, stmt::Discard, stmt::Break, stmt::Continue, stmt::While, stmt::Switch, stmt::SwitchLabel, stmt::MetaIteration, stmt::MetaLocalType>;

using DeclarationStorage = core::TypedPool<Declaration, decl::Function, decl::Class, decl::Variable>;

} // namespace frontend::ast
