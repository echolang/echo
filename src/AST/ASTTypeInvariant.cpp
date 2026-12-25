#include "AST/ASTTypeInvariant.h"

#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTCompleteness.h"
#include "AST/ASTConstness.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTConstructForward.h"
#include "AST/ASTCopy.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTValueType.h"
#include "AST/ASTZeroValue.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <functional>
#include <map>

namespace
{
    // the expression under the implicit casts and derefs a place is read through
    AST::ExprNode *under_derefs(AST::ExprNode *expr)
    {
        while (expr != nullptr) {
            expr = AST::strip_implicit_casts(expr);

            if (expr->get_node_type() != AST::NodeType::n_expr_deref) {
                return expr;
            }

            expr = static_cast<AST::DerefExprNode *>(expr)->operand;
        }

        return nullptr;
    }

    // is `base` the `$this` of a constructor or method of `type`
    bool is_own_receiver(AST::ExprNode *base, const AST::FunctionDeclNode *current, const AST::ComplexType *type)
    {
        AST::ExprNode *root = under_derefs(base);

        if (root == nullptr || root->get_node_type() != AST::NodeType::n_varref || current == nullptr) {
            return false;
        }

        const AST::VarDeclNode *local = AST::place_root_of(root);
        const AST::ComplexType *enclosing = AST::enclosing_type_of(*current);

        // the declaration, never its name: a static may name a parameter or a local `$this` too
        const AST::VarDeclNode *own = current->has_receiver() && !current->args.empty()
            ? current->args[0]
            : current->is_constructor() ? AST::constructor_this(*const_cast<AST::FunctionDeclNode *>(current)) : nullptr;

        return local != nullptr && local == own
            && enclosing != nullptr && enclosing->template_or_self() == type;
    }

    // a `$this` taken by value, which no obligation follows out of the method that consumed it
    bool is_consumed_receiver(AST::ExprNode *base, const AST::FunctionDeclNode *current)
    {
        AST::ExprNode *root = under_derefs(base);

        if (root == nullptr || current == nullptr || !current->has_receiver() || current->args.empty()) {
            return false;
        }

        const AST::VarDeclNode *own = current->args[0];
        return own != nullptr && AST::place_root_of(root) == own && !own->type().is_pointer();
    }

    // the types a value holds in storage of its own, its containers' elements among them, or it names: each
    // visited once, `visit` answering whether to stop there
    class HeldTypes
    {
    public:
        explicit HeldTypes(const AST::ContainerModels &models) : _models(models) {};

        // is a value of this type part of one of `outer`
        bool stores(const AST::ValueType &outer, const AST::ValueType &inner)
        {
            const AST::ValueType wanted = AST::ValueType::make_mutable(inner);

            _seen.clear();
            return stored_in(outer, [&](const AST::ValueType &part) { return part == wanted; });
        }

        // is any part of a value of this type plain storage
        bool stores_plain(const AST::ValueType &outer)
        {
            _seen.clear();
            return stored_in(outer, AST::storage_is_plain);
        }

        // what a value of this type can write that a value of `owner` stores, or none. a `T&` to a whole
        // `owner` writes its fields nowhere but in its own methods
        std::optional<AST::ValueType> writes_into(const AST::ValueType &type, const AST::ValueType &owner)
        {
            _named.clear();
            collect_written(type);

            for (const Written &written : _named) {
                if (written.type != owner && stores(owner, written.type)) {
                    return written.type;
                }

                // a raw address of plain storage may have been cast from one of any other
                if (written.raw && AST::storage_is_plain(written.type) && stores_plain(owner)) {
                    return written.type;
                }
            }

            return std::nullopt;
        }

        std::vector<AST::ValueType> written_through(const AST::ValueType &type)
        {
            std::vector<AST::ValueType> found;

            _named.clear();
            collect_written(type);

            for (const Written &written : _named) {
                found.push_back(written.type);
            }

            return found;
        }

    private:
        // a type written through an address, and whether that is a `ptr<T>`
        struct Written
        {
            AST::ValueType type;
            bool raw = false;
        };

        typedef std::function<bool(const AST::ValueType &)> Wanted;

        const AST::ContainerModels &_models;
        std::vector<const AST::ComplexType *> _seen;
        std::vector<Written> _named;

        // the struct or enum behind a type, once
        const AST::ComplexType *entered(const AST::ValueType &type)
        {
            const AST::ComplexType *complex = type.is_struct() || type.is_enum() ? type.get_complex_type() : nullptr;

            if (complex == nullptr || std::ranges::find(_seen, complex) != _seen.end()) {
                return nullptr;
            }

            _seen.push_back(complex);
            return complex;
        }

        // the standard library's own words hold what its containers own, which its arguments say
        static bool owns_its_words(const AST::ComplexType &complex)
        {
            return AST::RunningCode::is_supplied_type(complex);
        }

        bool stored_in(const AST::ValueType &outer, const Wanted &wanted)
        {
            if (wanted(AST::ValueType::make_mutable(outer))) {
                return true;
            }

            if (outer.is_inline_array()) {
                return stored_in(outer.array_element(), wanted);
            }

            const AST::ComplexType *complex = entered(outer);

            if (complex == nullptr) {
                return false;
            }

            const auto holds = [&](const AST::ValueType &part) { return stored_in(part, wanted); };

            if (owns_its_words(*complex) && std::ranges::any_of(complex->instantiation_args, holds)) {
                return true;
            }

            for (size_t i = 0; i < complex->property_count(); i++) {
                if (holds(complex->get_property_type(i))) {
                    return true;
                }
            }

            return false;
        }

        void collect_written(const AST::ValueType &type)
        {
            if (type.is_pointer()) {
                if (!type.pointee().is_const()) {
                    _named.push_back(Written { type.pointee(), type.is_nullable() });
                }

                collect_written(type.pointee());
                return;
            }

            if (type.is_inline_array()) {
                collect_written(type.array_element());
                return;
            }

            const AST::ComplexType *complex = entered(type);

            if (complex == nullptr) {
                return;
            }

            const AST::ContainerModel model = _models.model_of(complex);
            const bool views = model == AST::ContainerModel::t_window || model == AST::ContainerModel::t_cursor;
            const bool owns = owns_its_words(*complex);

            for (const AST::ValueType &argument : complex->instantiation_args) {
                if (views && !argument.is_const()) {
                    _named.push_back(Written { argument, false });
                }

                if (owns) {
                    collect_written(argument);
                }
            }

            for (size_t i = 0; i < complex->property_count(); i++) {
                const AST::ValueType &property = complex->get_property_type(i);

                if (!owns || !property.is_pointer() || !property.is_nullable()) {
                    collect_written(property);
                }
            }
        }
    };
};

bool AST::value_stores(const AST::ValueType &outer, const AST::ValueType &inner, const AST::ContainerModels &models)
{
    return HeldTypes(models).stores(outer, inner);
}

std::vector<AST::ValueType> AST::written_through(const AST::ValueType &type, const AST::ContainerModels &models)
{
    return HeldTypes(models).written_through(type);
}

bool AST::law_is_invariant(const AST::FunctionDeclNode &law)
{
    return law.is_law() && law.law_owner != nullptr && law.law_owner->kind == ComplexTypeKind::t_struct;
}

std::vector<AST::FunctionDeclNode *> AST::type_invariants(const AST::ComplexType &type)
{
    std::vector<FunctionDeclNode *> invariants;
    const ComplexType *declared = type.template_or_self();

    for (FunctionDeclNode *law : declared->law_members()) {
        if (!law_is_invariant(*law)) {
            continue;
        }

        // a generic struct's at one of its types is the template's instance there, once minted
        if (law->is_generic() && declared != &type) {
            if (FunctionDeclNode *instance = law->instance_for(type.instantiation_args)) {
                invariants.push_back(instance);
            }

            continue;
        }

        invariants.push_back(law);
    }

    return invariants;
}

const AST::FunctionDeclNode *AST::invariant_any_bytes_break(const AST::ValueType &type)
{
    if (type.is_inline_array()) {
        return invariant_any_bytes_break(type.array_element());
    }

    if (!type.is_struct() || type.get_complex_type() == nullptr || has_layout_cycle(type)) {
        return nullptr;
    }

    const ComplexType *ct = type.get_complex_type();

    // a template's invariant holds at each of its types, minted there or not
    if (const std::vector<FunctionDeclNode *> laws = type_invariants(*ct->template_or_self()); !laws.empty()) {
        return laws.front();
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        if (const FunctionDeclNode *law = invariant_any_bytes_break(ct->get_property_type(i))) {
            return law;
        }
    }

    return nullptr;
}

std::vector<AST::InvariantProducer> AST::invariant_producers(AST::Bundle &bundle, const AST::ComplexType &type)
{
    std::vector<InvariantProducer> producers;
    std::map<std::string, size_t> seen;

    const auto add = [&](FunctionDeclNode *decl, const std::string &word) {
        const size_t count = ++seen[word];
        producers.push_back(InvariantProducer { decl, count == 1 ? word : fmt::format("{}${}", word, count) });
    };

    // a synthesized copy is the value it copies, and keeps whatever that value holds
    for (FunctionDeclNode *ctor : constructors_of(ValueType::make_complex(const_cast<ComplexType *>(&type)), bundle.collector.functions)) {
        if (ctor->is_constructor() && !(ctor->is_implicitly_generated && is_copy_function(ctor))) {
            add(ctor, "constructor");
        }
    }

    for (FunctionDeclNode *method : type.methods()) {
        if (method->has_receiver() && !method->is_destructor() && !method->is_init()
            && !method->args.empty() && method->args[0] != nullptr
            && method->args[0]->type().is_pointer() && !receiver_is_const(*method)) {
            add(method, method->func_name());
        }
    }

    // a type whose zero-filled storage is no value never starts from it
    if (!zero_value_refusal(ValueType::make_complex(const_cast<ComplexType *>(&type))).has_value()) {
        add(nullptr, "$zero");
    }

    return producers;
}

bool AST::is_invariant_producer(const AST::FunctionDeclNode &decl)
{
    ValueType made;

    if (decl.is_constructor()) {
        made = decl.get_return_type();
    }
    else if (decl.has_receiver() && !decl.is_destructor() && !decl.is_init() && !decl.args.empty() && decl.args[0] != nullptr
        && decl.args[0]->type().is_pointer() && !receiver_is_const(decl)) {
        made = decl.args[0]->type().pointee();
    }
    else {
        return false;
    }

    // the declared type's, whether or not they were minted at this one
    return made.is_struct() && made.get_complex_type() != nullptr
        && !type_invariants(*made.get_complex_type()->template_or_self()).empty();
}

std::string AST::invariant_obligation_name(const AST::InvariantObligation &obligation)
{
    const ComplexType *declared = obligation.type->template_or_self();
    std::string type = declared->declaration != nullptr
        ? declared->declaration->namespaced_type_name()
        : declared->name.value_or("<anonymous>");

    // a generic struct's is owed at each of its types
    if (obligation.type->is_instantiated()) {
        std::string arguments;

        for (const ValueType &argument : obligation.type->instantiation_args) {
            arguments += (arguments.empty() ? "" : ", ") + argument.get_type_desciption();
        }

        type = fmt::format("{}<{}>", type, arguments);
    }

    return fmt::format("{}::{}::{}", type, obligation.producer.name, law_display_name(*obligation.invariant));
}

std::string AST::invariant_producer_words(const AST::InvariantObligation &obligation)
{
    const FunctionDeclNode *decl = obligation.producer.decl;

    if (decl == nullptr) {
        return "the zero value a declaration with no initializer holds";
    }

    return fmt::format("the {} '{}'", decl->is_constructor() ? "constructor" : "method", decl->signature_description());
}

std::vector<AST::InvariantObligation> AST::invariant_obligations(AST::Bundle &bundle)
{
    std::vector<InvariantObligation> owed;

    for (auto &module : bundle.modules) {
        for (TypeDeclNode *node : module->nodes.of_type<TypeDeclNode>()) {
            ComplexType &type = node->complex_type();
            const std::vector<FunctionDeclNode *> invariants = type_invariants(type);

            if (invariants.empty() || type.template_or_self() != &type) {
                continue;
            }

            if (!node->is_generic()) {
                const std::vector<InvariantProducer> producers = invariant_producers(bundle, type);

                for (FunctionDeclNode *invariant : invariants) {
                    for (const InvariantProducer &producer : producers) {
                        owed.push_back(InvariantObligation { &type, module.get(), invariant, producer });
                    }
                }

                continue;
            }

            // a generic struct's, at each of its types the program builds, by its producers there
            const std::vector<InvariantProducer> templates = invariant_producers(bundle, type);
            std::vector<std::pair<std::string, ComplexType *>> types;

            for (ComplexType *at : bundle.collector.type_registry.instantiations()) {
                if (at != nullptr && at->template_or_self() == &type
                    && std::ranges::none_of(at->instantiation_args, [](const ValueType &arg) { return contains_type_param(arg); })) {
                    types.emplace_back(ValueType::make_struct(at).get_type_desciption(), at);
                }
            }

            // the registry's order is a hash's: the run reports them in one that does not move
            std::sort(types.begin(), types.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

            for (const auto &[spelled, at] : types) {

                std::vector<InvariantProducer> producers;

                for (const InvariantProducer &producer : templates) {
                    FunctionDeclNode *instance = producer.decl == nullptr ? nullptr : producer.decl->instance_for(at->instantiation_args);

                    // one never minted stays owed, and a template cannot be read: it is never proven
                    producers.push_back(InvariantProducer { instance != nullptr ? instance : producer.decl, producer.name });
                }

                for (FunctionDeclNode *invariant : type_invariants(*at)) {
                    for (const InvariantProducer &producer : producers) {
                        owed.push_back(InvariantObligation { at, module.get(), invariant, producer });
                    }
                }
            }
        }
    }

    return owed;
}

std::optional<std::string> AST::invariant_write_refusal(
    AST::ExprNode *place,
    const AST::FunctionDeclNode *current_function,
    const AST::ChainBases &chains
)
{
    // a law and a proof build what they reason about, and nothing runs them
    if (current_function != nullptr && current_function->is_law_or_proof()) {
        return std::nullopt;
    }

    std::vector<std::pair<ExprNode *, bool>> pending{ { place, false } };

    while (!pending.empty()) {
        const auto [reached, behind_chain] = pending.back();
        ExprNode *at = strip_implicit_casts(reached);
        pending.pop_back();

        if (at == nullptr) {
            continue;
        }

        if (at->get_node_type() == NodeType::n_member_access) {
            auto &member = static_cast<MemberAccessNode &>(*at);
            ExprNode *base = member.base_expr();
            const ValueType owner = member.base_target_type();

            if (owner.is_struct()) {
                const ComplexType *type = owner.get_complex_type()->template_or_self();
                const std::vector<FunctionDeclNode *> invariants = type_invariants(*type);

                if (!invariants.empty() && is_own_receiver(base, current_function, type)
                    && is_consumed_receiver(base, current_function)) {
                    return fmt::format(
                        "'{}' is a field of '{}', whose invariant '{}' every value keeps: a method that takes "
                        "'$this' by value owes it nothing, so only one that borrows '$this' writes a field.",
                        member.get_member_name().value(),
                        type->name.value_or("<anonymous>"),
                        law_display_name(*invariants.front())
                    );
                }

                if (!invariants.empty() && !is_own_receiver(base, current_function, type)) {
                    return fmt::format(
                        "'{}' is a field of '{}', whose invariant '{}' every value keeps: only its own "
                        "constructors and methods write a field, through '$this'.",
                        member.get_member_name().value(),
                        type->name.value_or("<anonymous>"),
                        law_display_name(*invariants.front())
                    );
                }
            }
        }

        // the container of an element is a borrow of its own, asked where it is lent. what a `?->` was opened
        // on was read before the write was in sight
        if (!behind_chain && at->get_node_type() == NodeType::n_expr_index && static_cast<IndexExprNode *>(at)->element_call != nullptr) {
            continue;
        }

        const auto outer = place_opened_on(*at, chains);

        if (!outer.has_value()) {
            return "nothing says what storage this write reaches, so it may be a field of a type with an invariant.";
        }

        for (ExprNode *next : *outer) {
            pending.emplace_back(next, behind_chain || at->get_node_type() == NodeType::n_expr_chain_base);
        }
    }

    return std::nullopt;
}

std::optional<std::string> AST::invariant_address_result_refusal(
    const AST::FunctionDeclNode &method,
    const AST::ContainerModels &models
)
{
    if (!method.has_receiver() || method.is_law_or_proof()) {
        return std::nullopt;
    }

    const ComplexType *owner = enclosing_type_of(method);

    if (owner == nullptr || owner->kind != ComplexTypeKind::t_struct) {
        return std::nullopt;
    }

    const std::vector<FunctionDeclNode *> invariants = type_invariants(*owner->template_or_self());
    const ValueType returned = method.get_return_type();

    if (invariants.empty()) {
        return std::nullopt;
    }

    const auto refusal = [&](const std::string &holding, const std::string &instead) {
        return fmt::format(
            "'{}' answers {} from '{}', whose invariant '{}' every value keeps: a caller could write "
            "a field through it. Answer {}, or a copy.",
            method.func_name(),
            holding,
            owner->name.value_or("<anonymous>"),
            law_display_name(*invariants.front()),
            instead
        );
    };

    if (returned.is_pointer() && !returned.pointee().is_const()) {
        const ValueType lent = returned.pointee();

        // the whole value lent is written through its fields, which the write rule reads as ever
        if (!lent.has_complex_type() || lent.get_complex_type()->template_or_self() != owner->template_or_self()) {
            return refusal(fmt::format("a mutable '{}'", returned.get_type_desciption()), "a 'const' address");
        }

        return std::nullopt;
    }

    // a method that only reads its receiver has no mutable way in to hand out
    if (method.args.empty() || method.args[0] == nullptr || receiver_is_const(method)) {
        return std::nullopt;
    }

    const ValueType receiver = AST::value_type_of(method.args[0]->type());

    if (const std::optional<ValueType> written = HeldTypes(models).writes_into(returned, receiver)) {
        return refusal(
            fmt::format("a '{}', which can hold a mutable way to a '{}'", returned.get_type_desciption(), written->get_type_desciption()),
            "one that only reads"
        );
    }

    return std::nullopt;
}
