#include "Compiler/LawCallSites.h"

#include "AST/ASTArgumentStorage.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCopy.h"
#include "AST/ASTFile.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTLawTerm.h"
#include "AST/ASTLiveBorrows.h"
#include "AST/ASTModule.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>

namespace
{
    typedef AST::FunctionDeclNode Function;

    // what every instance of one written function is found under
    const Function *written(const Function *decl)
    {
        while (decl != nullptr && decl->template_ref != nullptr) {
            decl = decl->template_ref;
        }

        return decl;
    }

    // what an object, a static or a closure keeps: every field's, static's and capture's type
    std::vector<AST::ValueType> shared_types(AST::Bundle &bundle)
    {
        std::vector<AST::ValueType> out;

        const auto add = [&](const AST::ComplexType &type, bool supplied) {
            for (const AST::VarDeclNode *property : type.static_properties()) {
                if (property != nullptr && property->has_type()) {
                    out.push_back(property->type());
                }
            }

            if (type.kind != AST::ComplexTypeKind::t_class) {
                return;
            }

            // the library's raw addresses are of what it owns
            out.insert(out.end(), type.instantiation_args.begin(), type.instantiation_args.end());

            for (size_t i = 0; i < type.property_count(); i++) {
                const AST::ValueType property = type.get_property_type(i);

                if (!supplied || !property.is_pointer() || !property.is_nullable()) {
                    out.push_back(property);
                }
            }
        };

        for (auto &module : bundle.modules) {
            for (AST::TypeDeclNode *decl : module->nodes.of_type<AST::TypeDeclNode>()) {
                add(decl->complex_type(), module->compiler_supplied);
            }

            for (const AST::ClosureExprNode *closure : module->nodes.of_type<AST::ClosureExprNode>()) {
                for (const AST::ExprNode *captured : closure->captured_values) {
                    if (captured != nullptr) {
                        out.push_back(captured->result_type());
                    }
                }
            }
        }

        for (const AST::ComplexType *type : bundle.collector.type_registry.instantiations()) {
            add(*type, AST::RunningCode::is_supplied_type(*type));
        }

        return out;
    }

    // a body of the program, or a file root's statements
    struct Written
    {
        const Function *decl = nullptr;
        const AST::NodeReferenceList *statements = nullptr;
        bool supplied = false;
    };

    std::vector<Written> bodies_of(AST::Bundle &bundle)
    {
        std::vector<Written> out;

        for (auto &module : bundle.modules) {
            for (const Function *fn : module->nodes.of_type<Function>()) {
                if (fn->body != nullptr && !fn->is_generic() && !fn->is_law_or_proof() && !AST::is_specification(fn)
                    && !AST::is_over_law_carrier(*fn) && !AST::body_is_dormant(*fn)) {
                    out.push_back({ fn, &fn->body->children, AST::RunningCode::is_supplied(*fn) });
                }
            }

            for (AST::File &file : module->files()) {
                if (file.root != nullptr) {
                    out.push_back({ nullptr, &file.root->children, module->compiler_supplied });
                }
            }
        }

        return out;
    }
};

Compiler::LawCallSites::LawCallSites(AST::Bundle &bundle, AST::BorrowQuestions &questions) :
    _bundle(bundle),
    _borrows(questions.live_borrows(AST::BorrowReader::t_program)),
    _code(_borrows.questions(), [this](const Function &decl) -> const std::vector<const Function *> & { return runs(decl); }),
    _storage(_borrows.questions(), _code),
    _keeping(_storage, _borrows.questions(), _code)
{
}

void Compiler::LawCallSites::read_bodies()
{
    if (_read) {
        return;
    }

    _read = true;

    std::set<const Function *> reached;
    std::set<const Function *> called_back;
    std::set<const Function *> addressed;
    std::vector<const Function *> own;

    const auto reach = [&](const Function *decl) {
        if (decl != nullptr && reached.insert(decl).second) {
            _reached.push_back(decl);
        }
    };

    for (const Written &one : bodies_of(_bundle)) {
        Body *body = &_storage.body_of(one.decl, *one.statements);
        _bodies.push_back(body);
        _body_of.emplace(one.decl, body);

        if (one.decl != nullptr && one.decl->is_member()) {
            _members.push_back(one.decl);
        }

        if (one.decl != nullptr && !one.supplied) {
            own.push_back(one.decl);
        }

        for (const AST::FunctionCallExprNode *call : body->calls) {
            reach(call->decl);

            // the library's generic code calls the program's operators and overloads
            if (one.supplied && call->decl != nullptr) {
                called_back.insert(call->decl);
            }
        }

        for (const AST::FunctionRefExprNode *ref : body->addresses_taken) {
            reach(ref->decl);
            called_back.insert(ref->decl);
            addressed.insert(ref->decl);
        }
    }

    const std::vector<const AST::Module *> unseen = AST::unseen_modules(_bundle);

    // a call through an interface may run one of a framework's own
    for (const AST::Module *module : unseen) {
        for (const Function *fn : module->nodes.of_type<Function>()) {
            if (fn->body_unseen && fn->is_member()) {
                _members.push_back(fn);
            }
        }
    }

    for (const Function *member : _members) {
        reach(member);
    }

    read_unseen_calls(unseen);

    // through an interface, any member that answers it
    std::set<const Function *> run_by_library(_called_unseen.begin(), _called_unseen.end());

    for (const Function *decl : called_back) {
        const std::vector<const Function *> &run = runs(*decl);
        run_by_library.insert(run.begin(), run.end());
    }

    AST::RunningCode::Program program;

    for (const Function *decl : own) {
        const bool value = decl->is_closure || addressed.contains(decl);

        if (value) {
            program.values.push_back(decl);
        }

        // what the library ends is told by the types it is handed
        const bool planted = AST::RunningCode::is_teardown(*decl) && !decl->is_destructor();

        if (!planted && (value || decl->is_destructor() || run_by_library.contains(decl))) {
            program.callbacks.push_back(decl);
        }
    }

    for (const Body *body : _bodies) {
        program.closures.insert(program.closures.end(), body->closures.begin(), body->closures.end());

        for (const AST::FunctionCallExprNode *call : body->calls) {
            if (body->decl == nullptr) {
                program.started.push_back(call->decl);
            }
        }
    }

    program.functions = std::move(own);
    program.unseen = unseen;
    _code.set_program(std::move(program));
    _storage.settle_callbacks();
    _keeping.set_shared(shared_types(_bundle));
}

void Compiler::LawCallSites::read_unseen_calls(const std::vector<const AST::Module *> &unseen)
{
    if (unseen.empty()) {
        return;
    }

    std::set<const Function *> found;

    for (const Body *body : _bodies) {
        if (body->decl != nullptr && !body->decl->is_closure && body->decl->declared_in.module != nullptr
            && body->decl->declared_in.module->code_unseen) {
            found.insert(body->decl);
        }
    }

    for (auto &module : _bundle.modules) {
        for (AST::TypeDeclNode *decl : module->nodes.of_type<AST::TypeDeclNode>()) {
            const AST::ComplexType &type = decl->complex_type();

            if (type.is_interface_kind() && AST::may_name(unseen, type)) {
                for (const Function *requirement : type.methods()) {
                    const std::vector<const Function *> &answers = runs(*requirement);
                    found.insert(answers.begin(), answers.end());
                }
            }

            // a table of statics the image loads
            for (const AST::ValueType &conformance : type.extern_conformances()) {
                if (AST::may_name(unseen, *conformance.get_complex_type())) {
                    found.insert(type.static_methods().begin(), type.static_methods().end());
                }
            }
        }
    }

    std::copy_if(found.begin(), found.end(), std::back_inserter(_called_unseen), [](const Function *decl) {
        return decl != nullptr && decl->body != nullptr;
    });
}

const std::vector<const AST::FunctionDeclNode *> &Compiler::LawCallSites::runs(const AST::FunctionDeclNode &decl)
{
    // its own, and through an interface any member of the requirement's name
    const auto known = _run_by.find(&decl);

    if (known != _run_by.end()) {
        return known->second;
    }

    std::vector<const Function *> out { &decl };

    if (decl.is_interface_requirement()) {
        for (const Function *member : _members) {
            if (member->func_name() == decl.func_name() && member->args.size() == decl.args.size()) {
                out.push_back(member);
            }
        }
    }

    return _run_by.emplace(&decl, std::move(out)).first->second;
}

bool Compiler::LawCallSites::asks(const AST::FunctionDeclNode &decl)
{
    for (size_t i = 0; i < decl.args.size(); i++) {
        if (decl.args.size() > 1 && decl.args[i] != nullptr && _borrows.questions().writes(decl, i).any) {
            return true;
        }
    }

    return false;
}

const std::vector<AST::KeptBorrow> &Compiler::LawCallSites::kept()
{
    if (!_kept.has_value()) {
        read_bodies();

        std::vector<Body *> own;

        for (Body *body : _bodies) {
            if (body->decl == nullptr || !AST::RunningCode::is_supplied(*body->decl)) {
                own.push_back(body);
            }
        }

        _kept = _keeping.find(own);
    }

    return *_kept;
}

std::vector<AST::ValueType> Compiler::LawCallSites::made_by(const AST::FunctionDeclNode &decl)
{
    std::vector<AST::ValueType> made;
    std::set<const Function *> seen { &decl };
    std::vector<const Function *> next { &decl };

    const auto note = [&](const AST::ValueType &type) {
        for (const AST::ValueType &one : _keeping.allocated_for(type)) {
            if (std::find(made.begin(), made.end(), one) == made.end()) {
                made.push_back(one);
            }
        }
    };

    const auto by_types = [&](const Function &one, const AST::ValueType &answer) {
        note(answer);

        for (const AST::VarDeclNode *param : one.args) {
            if (param != nullptr && param->has_type() && param->type().is_pointer() && !param->type().pointee().is_const()) {
                note(param->type().pointee());
            }
        }
    };

    by_types(decl, decl.get_return_type());

    while (!next.empty()) {
        const auto found = _body_of.find(next.back());
        next.pop_back();

        // the library's say it by their types
        if (found == _body_of.end() || AST::RunningCode::is_supplied(*found->first)) {
            continue;
        }

        const Body *body = found->second;

        for (const AST::FunctionCallExprNode *call : body->calls) {
            by_types(*call->decl, call->result_type());
        }

        const auto follow = [&](const std::vector<const Function *> &run) {
            for (const Function *one : run) {
                if (seen.insert(one).second) {
                    next.push_back(one);
                }
            }
        };

        for (const AST::Node *node : body->running) {
            const AST::Running running = _code.at(*node);
            follow(running.functions);

            if (running.called_back != nullptr) {
                follow(*running.called_back);
            }

            for (const AST::Running::End &end : running.ends) {
                follow(_code.ending(end.type).destructors);
            }
        }
    }

    return made;
}

TokenReference Compiler::LawCallSites::token_of(const AST::KeptBorrow &kept)
{
    for (const AST::Node *node : { kept.at, kept.statement, static_cast<const AST::Node *>(kept.in) }) {
        if (const TokenReference *token = node != nullptr ? AST::source_token_of(*node) : nullptr) {
            return *token;
        }
    }

    return kept.in->name_token.value();
}

const AST::KeptBorrow *Compiler::LawCallSites::writes_into(const AST::ValueType &owner)
{
    read_bodies();

    const auto [left, first] = _left.try_emplace(owner.get_complex_type());

    for (size_t i = 0; first && i < _bodies.size() && !left->second.has_value(); i++) {
        const Function *decl = _bodies[i]->decl;

        if (decl == nullptr || !decl->has_receiver() || decl->args.empty() || !decl->args[0]->type().is_pointer()) {
            continue;
        }

        if (AST::ValueType::make_mutable(decl->args[0]->type().pointee()) == AST::ValueType::make_mutable(owner)) {
            left->second = _keeping.left_by(*_bodies[i]);
        }
    }

    if (left->second.has_value()) {
        return &*left->second;
    }

    for (const AST::KeptBorrow &one : kept()) {
        if (_keeping.reaches_inside(one, owner)) {
            return &one;
        }
    }

    return nullptr;
}

std::unordered_map<const AST::FunctionDeclNode *, const AST::KeptBorrow *> Compiler::LawCallSites::joined(
    const std::vector<const AST::FunctionDeclNode *> &called,
    bool with_made
)
{
    std::unordered_map<const Function *, const AST::KeptBorrow *> found;
    std::map<const Function *, std::vector<const Function *>> asked_of;

    for (const Function *decl : called) {
        // nothing is read once a value has ended, and a copy the statement makes is made in no program
        if (!decl->args.empty() && !AST::RunningCode::is_teardown(*decl) && !AST::is_copy_function(decl)) {
            asked_of[written(decl)].push_back(decl);
        }
    }

    if (asked_of.empty()) {
        return found;
    }

    read_bodies();

    for (const Function *decl : _reached) {
        const auto known = asked_of.find(written(decl));

        if (known == asked_of.end() || decl->is_generic()) {
            continue;
        }

        if (kept().empty()) {
            break;
        }

        // a value handed over is the callee's own to write, whatever borrow of it comes beside it
        const bool apart = _keeping.owns_beside_a_borrow(*decl) || (asks(*decl) && _borrows.tells_arguments_apart(*decl));

        // and an allocation of its own may be the very one a borrow still names
        const std::vector<AST::ValueType> made = with_made ? made_by(*decl) : std::vector<AST::ValueType> {};

        if (!apart && made.empty()) {
            continue;
        }

        for (const AST::KeptBorrow &one : kept()) {
            if (_keeping.joins_arguments(one, *decl, apart, made)) {
                for (const Function *asked : known->second) {
                    found.emplace(asked, &one);
                }

                break;
            }
        }
    }

    return found;
}

std::unordered_map<const AST::FunctionDeclNode *, TokenReference> Compiler::LawCallSites::overlapping(
    const std::vector<const AST::FunctionDeclNode *> &called
)
{
    const AST::LiveBorrows::Questions &ask = _borrows.questions();
    AST::LiveBorrows &borrows = _borrows;
    AST::ArgumentStorage &storage = _storage;
    std::unordered_map<const Function *, TokenReference> found;

    // the functions asked about, under the one each was written as. a generic one is read by its law at types
    // nothing else shares, so whether it tells its arguments apart is asked of each instance the program has
    std::map<const Function *, std::vector<const Function *>> asked_of;

    for (const Function *decl : called) {
        std::vector<const Function *> &known = asked_of[written(decl)];

        if (std::find(known.begin(), known.end(), decl) != known.end()) {
            continue;
        }

        if (asks(*decl) && (decl->template_ref != nullptr || borrows.tells_arguments_apart(*decl))) {
            known.push_back(decl);
        }
    }

    std::erase_if(asked_of, [](const auto &entry) { return entry.second.empty(); });

    if (asked_of.empty()) {
        return found;
    }

    read_bodies();

    // two regions, said over a function's parameters, that each caller has to keep separate, and the
    // functions of `called` a call that does not breaks the reading of
    struct Demand
    {
        AST::Region written;
        AST::Region named;
        std::set<const Function *> answers;
    };

    std::unordered_map<const Function *, std::vector<Demand>> demands;

    const auto demand = [&](const Function &of, const AST::Region &written, const AST::Region &named, const std::set<const Function *> &answers) {
        std::vector<Demand> &known = demands[&of];

        for (Demand &one : known) {
            if (AST::ArgumentStorage::same(one.written, written) && AST::ArgumentStorage::same(one.named, named)) {
                const size_t before = one.answers.size();
                one.answers.insert(answers.begin(), answers.end());
                return one.answers.size() != before;
            }
        }

        known.push_back({ written, named, answers });
        return true;
    };

    // what a law reads of its function: every storage it writes through is apart from whatever another
    // argument names, as the types of the instance called go
    std::set<const Function *> read;

    const auto read_demands = [&](const Function &decl) {
        const auto known = asked_of.find(written(&decl));

        if (known == asked_of.end() || !read.insert(&decl).second || !borrows.tells_arguments_apart(decl)) {
            return;
        }

        const std::set<const Function *> answers(known->second.begin(), known->second.end());

        for (size_t i = 0; i < decl.args.size(); i++) {
            if (decl.args[i] == nullptr || !decl.args[i]->has_type() || !decl.args[i]->type().is_pointer() || !ask.writes(decl, i).any) {
                continue;
            }

            const AST::Region lent = AST::ArgumentStorage::lent(*decl.args[i]);

            for (size_t j = 0; j < decl.args.size(); j++) {
                if (j == i || decl.args[j] == nullptr) {
                    continue;
                }

                for (const AST::Region &named : storage.named_through(*decl.args[j])) {
                    if (storage.may_be_one(lent.type, named.type)) {
                        demand(decl, lent, named, answers);
                    }
                }
            }
        }
    };

    for (const Function *decl : _reached) {
        read_demands(*decl);
    }

    const auto report = [&](const std::set<const Function *> &answers, const AST::Node &at) {
        const TokenReference *token = AST::source_token_of(at);

        for (const Function *decl : answers) {
            if (token != nullptr) {
                found.emplace(decl, *token);
            }
            else if (decl->name_token.has_value()) {
                found.emplace(decl, decl->name_token.value());
            }
        }
    };

    const auto check = [&](AST::ArgumentStorage::Body &body, AST::FunctionCallExprNode &call, const Function &callee, const Demand &one) {
        bool grew = false;

        for (const AST::Region &written : storage.at_call(one.written, callee, call.arguments, body)) {
            for (const AST::Region &named : storage.at_call(one.named, callee, call.arguments, body)) {
                switch (storage.separation(written, named)) {
                    case AST::Separation::t_separate:
                        break;

                    case AST::Separation::t_may_be_one:
                        report(one.answers, call);
                        return grew;

                    // a closure's callers name no function to look for
                    case AST::Separation::t_caller_decides:
                        if (body.decl == nullptr || body.decl->is_closure) {
                            report(one.answers, call);
                            return grew;
                        }

                        grew = demand(*body.decl, written, named, one.answers) || grew;
                        break;
                }
            }
        }

        return grew;
    };

    // a body handing its own parameters on asks the same of its callers, until none is new
    for (bool grew = true; grew;) {
        grew = false;

        for (AST::ArgumentStorage::Body *body : _bodies) {
            for (AST::FunctionCallExprNode *call : body->calls) {
                for (const Function *callee : runs(*call->decl)) {
                    const auto known = demands.find(callee);

                    if (known == demands.end()) {
                        continue;
                    }

                    // a call back into the body's own function adds to the list being read
                    const std::vector<Demand> asked = known->second;

                    for (const Demand &one : asked) {
                        grew = check(*body, *call, *callee, one) || grew;
                    }
                }
            }
        }
    }

    // called by code nobody here sees, with whatever arguments
    for (const Function *decl : _called_unseen) {
        const auto known = demands.find(decl);

        for (const Demand &one : known != demands.end() ? known->second : std::vector<Demand> {}) {
            report(one.answers, *decl);
        }
    }

    // called through its address, with whatever arguments
    for (const AST::ArgumentStorage::Body *body : _bodies) {
        for (const AST::FunctionRefExprNode *ref : body->addresses_taken) {
            const auto known = demands.find(ref->decl);

            for (const Demand &one : known != demands.end() ? known->second : std::vector<Demand> {}) {
                report(one.answers, *ref);
            }
        }
    }

    return found;
}
