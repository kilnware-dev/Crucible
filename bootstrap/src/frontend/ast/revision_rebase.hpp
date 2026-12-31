#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include <functional>
#include <set>
#include <unordered_set>
#include <unordered_map>

namespace frontend::ast {

// Pre-lowering AST roots are indexed by source. Rebase only the reachable
// payloads of affected sources, never stale local nodes from replaced bodies.
struct RevisionRoots {
    struct File {
        std::vector<usize> functions, classes, aliases, concepts, literals, globals, constants, attributes, abstract_spaces, abstract_classes;
    };
    std::unordered_map<SourceFile::ID,File,SourceFile::ID::Hash> files;

    explicit RevisionRoots(const ast_context& context) {
        const auto add=[&](const auto& values,auto field,auto file) {
            for (usize index=0;index<values.size();++index)
                (files[file(values[index])].*field).push_back(index);
        };
        auto span_file=[](const auto& value){return value.span.file;};
        add(context.declarations.pool<decl::Function>(),&File::functions,span_file);
        add(context.declarations.pool<decl::Class>(),&File::classes,span_file);
        add(context.type_aliases,&File::aliases,span_file);
        add(context.concepts,&File::concepts,span_file);
        add(context.literal_functions,&File::literals,span_file);
        add(context.qualified_constants,&File::constants,span_file);
        add(context.attributes,&File::attributes,span_file);
        add(context.abstract_spaces,&File::abstract_spaces,span_file);
        add(context.abstract_classes,&File::abstract_classes,span_file);
        add(context.globals,&File::globals,[](const auto& value){return value.declaration.span.file;});
    }
};

// AST references carry a source span as well as a stable pool ID. Those
// spans are translated even when the referenced payload has already been
// visited. Each actual payload is translated at most once.
class RevisionRebaser {
    ast_context& context;
    const std::function<bool(SourceSpan&)>& translate;
    const std::set<usize>& dirty_functions;
    std::unordered_set<u64> expressions,statements,declarations;
    std::unordered_set<usize> types,syntax_types,parameters,templates;
    usize depth{};
    struct Scope { usize& depth; explicit Scope(usize& depth):depth(depth){++depth;} ~Scope(){--depth;} };

    template<class ID> static u64 key(ID id) {
        return (u64(id.kind.index()+1)<<32)|u64(id.index.index()+1);
    }
    template<class Range,class F> static bool every(Range&& range,F&& action) {
        for (auto& value:range) if (!action(value)) return false;
        return true;
    }
    bool span(SourceSpan& value) {return translate(value);}
    bool expression(Expression::ID& id) {
        if (!id.kind) return true;
        if (!span(id.span)) return false;
        if (!expressions.insert(key(id)).second) return true;
        Scope scope(depth);if(depth>512)return false;
        return context.expressions.visit(id,[&](auto& value){return payload(value);});
    }
    bool statement(Statement::ID& id) {
        if (!id.kind) return true;
        if (!span(id.span)) return false;
        if (!statements.insert(key(id)).second) return true;
        Scope scope(depth);if(depth>512)return false;
        return context.statements.visit(id,[&](auto& value){return payload(value);});
    }
    bool declaration(Declaration::ID& id) {
        if (!id.kind) return true;
        if (!span(id.span)) return false;
        if (!declarations.insert(key(id)).second) return true;
        Scope scope(depth);if(depth>512)return false;
        return context.declarations.visit(id,[&](auto& value){return payload(value);});
    }
    bool type(Type::ID id) {
        if (!id || !types.insert(id.index()).second) return true;
        Scope scope(depth);if(depth>512)return false;
        switch (context.types.get(id).kind) {
        case TypeKind::Error:case TypeKind::Builtin:return true;
        case TypeKind::Function: {
            const auto& fn=context.types.function(id);
            return every(fn.parameters,[&](auto value){return type(value);}) && type(fn.result);
        }
        case TypeKind::Dependent: {
            const auto syntax=context.types.dependent(id).syntax;
            if (!syntax || !syntax_types.insert(syntax.index()).second) return true;
            auto& value=context.type_syntax.mutable_get(syntax);
            return span(value.span) && expression(value.value_pattern) &&
                type_list(value.template_arguments) && every(value.suffixes,[&](auto& item){return expression(item.index);});
        }
        }
        return false;
    }
    bool type_list(const std::vector<Type::ID>& values) {
        return every(values,[&](auto value){return type(value);});
    }
    bool expression_list(std::vector<Expression::ID>& values) {
        return every(values,[&](auto& value){return expression(value);});
    }
    bool parameter_list(ParameterList::ID id) {
        if (!id || !parameters.insert(id.index()).second) return true;
        auto& value=context.parameter_lists.at(id.index());
        return type_list(value.types) && expression_list(value.defaults);
    }
    bool template_list(TemplateParameterList::ID id) {
        if (!id || !templates.insert(id.index()).second) return true;
        return every(context.template_parameter_lists.at(id.index()).parameters,[&](auto& item) {
            return span(item.span) && type(item.value_type) && type(item.default_type);
        });
    }
    bool requirements(std::vector<decl::Function::OperationRequirement>& values) {
        return every(values,[&](auto& value) {
            return span(value.span) && expression(value.expression) && type(value.owner_type) &&
                type_list(value.parameters) && type_list(value.results) && type_list(value.failures);
        });
    }
    bool payload(decl::Variable& value) {
        return type(value.type)&&expression(value.initializer)&&expression_list(value.constructor_arguments)&&
            expression(value.constructor_dispatch);
    }
    bool payload(decl::Function& value) {
        const bool dirty=value.id&&dirty_functions.contains(value.id.index());
        return span(value.span)&&template_list(value.template_parameters)&&parameter_list(value.parameters)&&
            type(value.return_type)&&type_list(value.return_alternatives)&&type_list(value.failure_types)&&
            type_list(value.specialization_arguments)&&requirements(value.requirements)&&
            every(value.concept_references,[&](auto& item){return span(item.span)&&type_list(item.arguments);})&&
            every(value.constructor_initializers,[&](auto& item){return span(item.span)&&expression(item.expression);})&&
            (dirty||statement(value.body));
    }
    bool payload(decl::Class& value) {
        return span(value.span)&&span(value.private_owner)&&template_list(value.template_parameters)&&
            type_list(value.specialization_arguments)&&payload(value.constraint)&&
            every(value.fields,[&](auto& item){return span(item.span)&&type(item.type)&&expression(item.name_expression);});
    }
    bool payload(expr::Integer&){return true;} bool payload(expr::Reference&){return true;}
    bool payload(expr::String&){return true;} bool payload(expr::Boolean&){return true;}
    bool payload(expr::Nullptr&){return true;} bool payload(expr::CountOf&){return true;}
    bool payload(expr::LiteralInvocation&){return true;}
    bool payload(expr::Call& value) {
        return span(value.lookup_span)&&expression_list(value.arguments)&&expression(value.receiver)&&
            expression(value.callee_expression)&&type_list(value.explicit_arguments)&&type(value.type_owner);
    }
    bool payload(expr::Binary& value){return expression(value.left)&&expression(value.right);}
    bool payload(expr::Conversion& value){return type(value.target)&&expression(value.operand);}
    bool payload(expr::MemberAccess& value){return expression(value.object)&&expression(value.name_expression);}
    bool payload(expr::Subscript& value){return expression(value.object)&&expression(value.index);}
    bool payload(expr::SizeOf& value){return type(value.type);}
    bool payload(expr::AlignOf& value){return type(value.type);}
    bool payload(expr::New& value){return type(value.type)&&expression_list(value.arguments)&&expression(value.storage);}
    bool payload(expr::Unary& value){return expression(value.operand);}
    bool payload(expr::ResultDispatch& value) {
        return expression(value.operand)&&type(value.target)&&every(value.branches,[&](auto& item){
            return type(item.type)&&expression(item.expression)&&span(item.span)&&statement(item.statement);
        });
    }
    bool payload(expr::Lambda& value) {
        return every(value.captures,[&](auto& item){return span(item.span)&&expression(item.initializer);})&&
            every(value.parameters,[&](auto& item){return span(item.span)&&type(item.type);})&&
            template_list(value.template_parameters)&&type(value.result)&&statement(value.body);
    }
    bool payload(expr::AssociatedBlock& value){return expression(value.operand)&&statement(value.body);}
    bool payload(expr::InitializerList& value){return expression_list(value.elements);}
    bool payload(expr::MetaIntrinsic& value){return expression_list(value.arguments);}
    bool payload(stmt::Return& value){return expression(value.expression);}
    bool payload(stmt::Block& value){return every(value.statements,[&](auto& item){return statement(item);});}
    bool payload(stmt::Expression& value){return expression(value.expression);}
    bool payload(stmt::Declaration& value){return declaration(value.declaration);}
    bool payload(stmt::Conditional& value){return expression(value.condition)&&statement(value.then_branch)&&statement(value.else_branch);}
    bool payload(stmt::For& value){return type(value.variable_type)&&expression(value.initializer)&&expression(value.condition)&&expression(value.increment)&&statement(value.body);}
    bool payload(stmt::Discard& value){return expression(value.expression);}
    bool payload(stmt::Break&){return true;} bool payload(stmt::Continue&){return true;}
    bool payload(stmt::While& value){return expression(value.condition)&&statement(value.body);}
    bool payload(stmt::Switch& value){return expression(value.selector)&&statement(value.body);}
    bool payload(stmt::SwitchLabel& value){return expression(value.value);}
    bool payload(stmt::MetaIteration& value){return statement(value.body);}
    bool payload(stmt::MetaLocalType&){return true;}

public:
    RevisionRebaser(ast_context& context,const std::function<bool(SourceSpan&)>& translate,
        const std::set<usize>& dirty):context(context),translate(translate),dirty_functions(dirty){}
    bool rebase(const RevisionRoots::File& roots) {
        auto& functions=context.declarations.pool<decl::Function>();
        auto& classes=context.declarations.pool<decl::Class>();
        for (auto index:roots.functions) {
            const Declaration::ID id{context.declarations.kind<decl::Function>(),Declaration::Index{static_cast<u32>(index+1)},functions.at(index).span};
            if (declarations.insert(key(id)).second&&!payload(functions.at(index)))return false;
        }
        for (auto index:roots.classes) {
            const Declaration::ID id{context.declarations.kind<decl::Class>(),Declaration::Index{static_cast<u32>(index+1)},classes.at(index).span};
            if (declarations.insert(key(id)).second&&!payload(classes.at(index)))return false;
        }
        for (auto index:roots.aliases) {auto& value=context.type_aliases.at(index);
            if(!span(value.span)||!span(value.private_owner)||!type(value.target)||!type_list(value.alternatives)||!template_list(value.template_parameters))return false;}
        for (auto index:roots.concepts) {auto& value=context.concepts.at(index);
            if(!span(value.span)||!template_list(value.parameters)||!requirements(value.requirements))return false;}
        for (auto index:roots.literals) {auto& value=context.literal_functions.at(index);
            if(!span(value.span)||!statement(value.body))return false;}
        for (auto index:roots.constants) {auto& value=context.qualified_constants.at(index);
            if(!span(value.span)||!type(value.type)||!expression(value.initializer))return false;}
        for (auto index:roots.globals) {auto& value=context.globals.at(index);
            if(!declaration(value.declaration)||!statement(value.initializer))return false;}
        for (auto index:roots.abstract_spaces) if (!span(context.abstract_spaces.at(index).span)) return false;
        for (auto index:roots.abstract_classes) {
            auto& model = context.abstract_classes.at(index);
            if (!span(model.span) || !type(model.target)) return false;
            for (auto& field : model.fields) if (!span(field.span) || !type(field.type)) return false;
        }
        for (auto index:roots.attributes) {auto& value=context.attributes.at(index);
            // Body-local attribute identities are not admitted by the
            // semantic replay certificate; reject rather than remap them.
            if(value.target.expression.kind||value.target.statement.kind)return false;
            if(!span(value.span)||!span(value.target.span)||!declaration(value.target.declaration)||
                !expression(value.key)||!expression(value.value)||!template_list(value.parameters))return false;
            const auto rebase_table=[&](auto&& self,auto& entries)->bool {
                for (auto& entry:entries) if (!expression(entry.key)||!expression(entry.value)||(entry.table&&!self(self,*entry.table))) return false;
                return true;
            };
            if (value.table && !rebase_table(rebase_table,*value.table)) return false;
        }
        return true;
    }
};

inline usize ast_storage_bytes(const ast_context& context) {
    return context.expressions.storage_bytes()+context.statements.storage_bytes()+context.declarations.storage_bytes()+
        context.types.storage_bytes()+context.type_syntax.storage_bytes()+
        context.parameter_lists.size()*sizeof(ParameterList)+context.template_parameter_lists.size()*sizeof(TemplateParameterList)+
        context.type_aliases.size()*sizeof(TypeAlias)+context.concepts.size()*sizeof(NamedConcept)+
        context.attributes.size()*sizeof(AttributeOccurrence)+context.literal_functions.size()*sizeof(ast_context::LiteralFunction)+
        context.globals.size()*sizeof(ast_context::Global)+context.qualified_constants.size()*sizeof(ast_context::QualifiedConstant)+
        context.abstract_spaces.size()*sizeof(ast_context::AbstractSpace)+
        context.abstract_classes.size()*sizeof(ast_context::AbstractClass);
}

} // namespace frontend::ast
