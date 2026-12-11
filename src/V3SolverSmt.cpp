// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
// DESCRIPTION: Verilator: SMT-LIB constraint solver back-end
//
// Code available from: https://verilator.org
//
//*************************************************************************
//
// This program is free software; you can redistribute it and/or modify it
// under the terms of either the GNU Lesser General Public License Version 3
// or the Perl Artistic License Version 2.0.
// SPDX-FileCopyrightText: 2003-2026 Wilson Snyder
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0
//
//*************************************************************************
// V3SolverSmt's Transformations:
//
// Implements V3SolverBackend for solvers driven through SMT-LIB2 text by the
// VlRandomizer runtime (include/verilated_random.h), e.g. z3 or cvc5.
//
// Each class with constraints:
//      * gets a VlRandomizer member ('constraint'), set up in new()
//      * each constraint block becomes a <name>_setup_constraint task, which
//        registers variables (write_var) and adds SMT-LIB expressions (hard,
//        soft) built by ConstraintExprVisitor; __Vsetup_constraints calls them
//        in priority order (deepest-nested global constraints first)
//      * randomize() clears, re-runs the setup and calls the solver; arrays
//        with constrained sizes take a two-phase solve (sizes, then elements)
//      * a size is solved where the setup of an enabled constraint names it, and
//        otherwise kept (IEEE 1800-2023 18.4): the setup sets a bit for an array's
//        size, and marks each element of an array whose size it names
// Each randomize() with {...} and std::randomize() with {...}:
//      * lowers its constraints into a local VlRandomizer, derived from the
//        class one for randomize() with {...}
//
// Runs within the V3Randomize pass, and uses the AstNode user fields it
// documents; those owned by this back-end are:
//  AstVar::user3()         -> bool. Handled in constraints (shared with front end)
//  AstClass::user3p()      -> AstVar*.  Constrained randomizer variable
//  AstConstraint::user2p() -> AstTask*. Pointer to constraint setup procedure
//  AstConstraint::user3p() -> AstTask*. Pointer to resize procedure
//  AstConstraintForeach::user3p() -> AstNodeStmt*. Dist bucket preamble stmts (foreach case)
//  AstVar::user4p()        -> AstVar*.  Size variable for constrained queues
//
//*************************************************************************

#include "V3PchAstNoMT.h"  // VL_MT_DISABLED_CODE_UNIT

#include "verilatedos.h"

#include "V3SolverSmt.h"

#include "V3Const.h"
#include "V3File.h"
#include "V3MemberMap.h"
#include "V3Randomize.h"
#include "V3Task.h"
#include "V3UniqueNames.h"

VL_DEFINE_DEBUG_FUNCTIONS;

//######################################################################
// Helpers shared by the lowering visitors

class SmtUtil final {
public:
    // Arrays reached through object handles whose sizes are solved, as 's.arr', by the name of
    // their size variable; references to clone
    using HandleSizeRefs = std::map<std::string, AstMemberRef*>;

    // Walk up the extends chain from classp to find the nearest ancestor (starting
    // with classp itself) that has its own persistent VlRandomizer generator
    // variable (stored in AstClass::user3p()). That is normally classp itself, or
    // otherwise the base-most class, since createRandomGenerator() only creates
    // one on a class that owns class-level constraints; a purely-derived class
    // with no constraints of its own has no user3p() and defers to its base.
    static AstVar* getRandomGenerator(AstClass* const classp) {
        if (classp->user3p()) return VN_AS(classp->user3p(), Var);
        if (classp->extendsp()) return getRandomGenerator(classp->extendsp()->classp());
        return nullptr;
    }

    // Create __Vsetup_constraints function if non existant inside memberMap,
    // if existant return one already present
    static AstTask* getCreateConstraintSetupFunc(AstClass* classp, VMemberMap& memberMap) {
        static const char* const name = "__Vsetup_constraints";
        AstTask* setupAllTaskp = VN_AS(memberMap.findMember(classp, name), Task);
        if (setupAllTaskp) return setupAllTaskp;
        setupAllTaskp = new AstTask{classp->fileline(), "__Vsetup_constraints"};
        setupAllTaskp->classMethod(true);
        setupAllTaskp->isVirtual(true);
        classp->addMembersp(setupAllTaskp);
        memberMap.insert(classp, setupAllTaskp);
        return setupAllTaskp;
    }

    // Solver variable name for a constrained dynamic or queue size.
    static std::string sizeVarName(const AstVar* const varp) {
        return "__V" + varp->name() + "_size";
    }

    // A solve-before item orders variables; it does not constrain container size.
    static bool isSolveBeforeItem(const AstNode* nodep) {
        while ((nodep = nodep->aboveLoopp())) {
            if (VN_IS(nodep, ConstraintBefore)) return true;
            if (VN_IS(nodep, ConstraintExpr)) return false;
        }
        return false;
    }

    // Build full path for a MemberRef chain (e.g., "obj.l2.l3.l4")
    static std::string buildMemberPath(const AstMemberRef* const memberRefp) {
        const AstNode* fromp = memberRefp->fromp();
        if (const AstVarRef* const refp = VN_CAST(fromp, VarRef)) {
            // Base case: reached root VarRef
            return refp->name() + "." + memberRefp->name();
        } else if (const AstMemberRef* const fromRefp = VN_CAST(fromp, MemberRef)) {
            // Recursive case: build path from outer levels
            return buildMemberPath(fromRefp) + "." + memberRefp->name();
        }
        memberRefp->v3fatalSrc("Unexpected node type in MemberRef chain");
        return "";
    }
    // Whether exprp is a member reached through object handles from a variable, as 's.arr'
    static bool isHandleChain(const AstNodeExpr* exprp) {
        if (!VN_IS(exprp, MemberRef)) return false;
        while (const AstMemberRef* const refp = VN_CAST(exprp, MemberRef)) exprp = refp->fromp();
        return VN_IS(exprp, VarRef);
    }

    // Look through unpacked array dimensions to the element type
    static AstNodeDType* arrayElementDTypep(AstNodeDType* dtypep) {
        dtypep = dtypep->skipRefToEnump();
        while (dtypep->isNonPackedArray()) dtypep = dtypep->subDTypep()->skipRefToEnump();
        return dtypep;
    }

    // SMT condition on __Ve holding for the enum's names, if dtypep is an enum or an array of
    // them; empty otherwise
    static std::string enumRange(AstNodeDType* dtypep) {
        const AstEnumDType* const enumDtp = VN_CAST(arrayElementDTypep(dtypep), EnumDType);
        if (!enumDtp) return "";
        std::string range = "(or";
        for (const AstEnumItem* const itemp : enumDtp->originalOrThisDTypep()->itemspList()) {
            range += " (= __Ve (_ bv" + VN_AS(itemp->valuep(), Const)->num().toDecimalU() + " "
                     + cvtToStr(enumDtp->width()) + "))";
        }
        return range + ")";
    }

    // Register a variable with the solver by the given write_var() call. The solver limits an
    // enum, or each element of an array of them, to the enum's names.
    static AstNodeStmt* makeRegistrationStmts(AstCMethodHard* writeVarp) {
        AstNodeStmt* const stmtsp = writeVarp->makeStmt();
        AstNodeExpr* const varExprp = writeVarp->pinsp();
        const std::string range = enumRange(varExprp->dtypep());
        if (range.empty()) return stmtsp;
        FileLine* const fl = writeVarp->fileline();
        AstNodeExpr* const namep = VN_AS(varExprp->nextp()->nextp(), NodeExpr);
        AstCMethodHard* const markp
            = new AstCMethodHard{fl, writeVarp->fromp()->cloneTree(false),
                                 VCMethod::RANDOMIZER_MARK_ENUM, namep->cloneTree(false)};
        markp->addPinsp(new AstConst{fl, AstConst::String{}, range});
        markp->dtypeSetVoid();
        stmtsp->addNext(markp->makeStmt());
        return stmtsp;
    }

    // Whether dtypep is, or contains anywhere through unpacked array/struct
    // nesting, a real value. A packed struct can't hold one (IEEE disallows
    // real as a packed-struct member), so it's never worth descending into.
    static bool dtypeContainsReal(AstNodeDType* dtypep) {
        dtypep = dtypep->skipRefp();
        if (AstNodeDType* const subp = dtypep->subDTypep()) return dtypeContainsReal(subp);
        if (const AstNodeUOrStructDType* const structp = VN_CAST(dtypep, NodeUOrStructDType)) {
            if (structp->packed()) return false;
            for (AstMemberDType* const memberp : structp->memberspList()) {
                if (dtypeContainsReal(memberp->subDTypep())) return true;
            }
            return false;
        }
        const AstBasicDType* const basicp = VN_CAST(dtypep, BasicDType);
        return basicp && basicp->isDouble();
    }
    // The class of the member refp selects if derived from the class of the handle it selects
    // it through, as a constraint of the derived class does (see V3Randomize), else nullptr
    static AstClass* downcastClassp(const AstMemberRef* refp) {
        const AstClassRefDType* const dtp
            = VN_CAST(refp->fromp()->dtypep()->skipRefp(), ClassRefDType);
        AstClass* const classp = VN_CAST(refp->varp()->user2p(), Class);
        if (!dtp || !classp || AstClass::isClassExtendedFrom(dtp->classp(), classp)) {
            return nullptr;
        }
        return classp;
    }
    // Condition that the class handles chainp passes through, outermost first, are not null, and
    // to objects with the members it selects, or nullptr if it passes through none: a null rand
    // object handle has nothing to randomize
    static AstNodeExpr* newHandlesNotNullp(AstNodeExpr* chainp) {
        AstNodeExpr* condp = nullptr;
        const auto prepend = [&](AstNodeExpr* testp) {
            condp = condp ? new AstLogAnd{testp->fileline(), testp, condp} : testp;
        };
        for (; chainp;
             chainp = VN_IS(chainp, MemberRef) ? VN_AS(chainp, MemberRef)->fromp() : nullptr) {
            FileLine* const fl = chainp->fileline();
            if (VN_IS(chainp->dtypep()->skipRefp(), ClassRefDType)) {
                prepend(
                    new AstNeq{fl, chainp->cloneTree(false), new AstConst{fl, AstConst::Null{}}});
            }
            const AstMemberRef* const refp = VN_CAST(chainp, MemberRef);
            if (AstClass* const classp = refp ? downcastClassp(refp) : nullptr) {
                prepend(V3Randomize::newIsAp(classp, refp->fromp()->cloneTree(false)));
            }
        }
        return condp;
    }
    // Classes derived from classp, at any depth
    static std::vector<AstClass*> derivedClassps(const AstClass* classp) {
        std::vector<AstClass*> derivedps;
        if (!classp->isExtended()) return derivedps;
        v3Global.rootp()->foreach([&](AstClass* const derivedp) {
            if (derivedp != classp && AstClass::isClassExtendedFrom(derivedp, classp)) {
                derivedps.push_back(derivedp);
            }
        });
        return derivedps;
    }
    // The bit set while a randomize() with solves the size it resizes array arrVarp to, telling
    // the constraints to leave out the array's reductions, which see its old elements
    static AstVar* getCreateResizingVarp(VMemberMap& memberMap, AstVar* const arrVarp) {
        AstClass* const classp = VN_AS(arrVarp->user2p(), Class);
        const std::string name = "__V" + arrVarp->name() + "_resizing";
        if (AstVar* const varp = VN_CAST(memberMap.findMember(classp, name), Var)) return varp;
        AstVar* const varp
            = new AstVar{arrVarp->fileline(), VVarType::MEMBER, name, arrVarp->findBitDType()};
        classp->addMembersp(varp);
        memberMap.insert(classp, varp);
        varp->user2p(classp);
        return varp;
    }
    // Constraint items are lowered in place, so while lowered they are held in the declarations
    // of a temporary block. When lowered to statements, the block stands where these go.
    static AstBegin* newItemsHolderp(FileLine* fl, AstNode* itemsp) {
        AstBegin* const holderp = new AstBegin{fl, "[EditWrapper]", nullptr, false};
        holderp->addDeclsp(itemsp);
        return holderp;
    }
    // Replace 'holderp' with the statements the items it holds were lowered to
    static void replaceWithLowered(AstBegin* holderp) {
        if (AstNode* const stmtsp = holderp->declsp()) {
            holderp->addNextHere(VN_AS(stmtsp->unlinkFrBackWithNext(), NodeStmt));
        }
        VL_DO_DANGLING(holderp->unlinkFrBack()->deleteTree(), holderp);
    }
};

//######################################################################
// Visitor that turns constraints into template strings for solvers

class ConstraintExprVisitor final : public VNVisitor {
    // NODE STATE
    // AstVar::user3() -> bool. Handled in constraints
    // AstNodeExpr::user1()    -> bool. Depending on a randomized variable
    // AstMemberRef::user2p()  -> AstNodeModule*. Pointer to containing module
    // VNuser3InUse m_inuser3; (Allocated for use in RandomizeVisitor)

    AstClass* const m_classp;  // Class being processed
    AstBegin* const m_inlineInitBlockp;  // Block to add write_var calls to
                                         // (may be null, then new() or m_constraintTaskp is used)
    // Setup task of the class constraint lowered, if not inline, which classes derived from its
    // class also call, unlike that class's __Vsetup_constraints
    AstNodeFTask* m_constraintTaskp = nullptr;
    AstVar* const m_genp;  // VlRandomizer variable of the class
    AstVar* m_randModeVarp;  // Relevant randmode state variable
    bool m_wantSingle = false;  // Whether to merge constraint expressions with LOGAND
    VMemberMap& m_memberMap;  // Member names cached for fast lookup
    const AstNode* m_assocFromp = nullptr;  // Associative array of the element lowered
    bool m_structSel = false;  // Marks when inside structSel
                               // (used to format "%s.%s" for struct arrays and nested structs)
    bool m_deferRandModeHoist = false;  // Wait for the complete struct member path
    std::set<std::string>& m_writtenVars;  // Track which variable paths have write_var generated
                                           // (shared across all constraints)
    std::set<std::string> m_inlineWrittenVars;  // Per-instance tracking for inline constraints
                                                // and per-call registrations
    VInsertionSet<AstVar*>* m_sizeConstrainedArraysp = nullptr;  // Arrays with size constraints
    AstNodeExpr* m_conditionp = nullptr;  // Condition under which current expression is defined
                                          // (nullptr == always defined)
    AstNodeFTask* m_prepareConstrainedArraysp = nullptr;  // Grow arrays for indexed struct access
    const SmtUtil::HandleSizeRefs* m_handleSizeRefsp = nullptr;  // Sized through handles
    uint32_t* m_uniqueConstraintIdp = nullptr;  // Current ID of unique call
    V3UniqueNames& m_uniqueNames;  // Unique names of temporaries, and of blocks holding them
    // First expression found under an inside index
    AstNode* m_firstExpressionInsideIndexp = nullptr;
    AstBegin* m_foreachBodyp = nullptr;  // Holder of the body of the innermost constraint-foreach
    std::set<const AstVar*> m_foreachIdxVars;  // Index vars of all enclosing constraint-foreaches
    // Solver variables named by constraints folded into a single expression (m_wantSingle)
    // by a top-level if; empty except between that fold and m_foldTakerp taking them over
    std::set<std::string> m_constraintVars;
    // Constraint replacing the top-level if whose folded names m_constraintVars holds
    const AstConstraintExpr* m_foldTakerp = nullptr;
    // Where the variable references being lowered record their solver names. Set by
    // visit(AstConstraintExpr*), the only visit reaching a variable reference: the other
    // constraint items either move their expressions into one or never iterate them.
    std::set<std::string>* m_constraintVarsp = nullptr;

    class NestedAccessPath final {
        AstMemberRef* m_topNestedArrayMemberRefp
            = nullptr;  // Top node of nested array/member access
        AstSFormatF* m_nestedNameFormatTopp = nullptr;  // Top node of variable's name format
        AstSFormatF* m_nestedNameFormatp = nullptr;  // Last node of variable's name format
        AstNode** m_firstExpressionInsideIndexPointerp
            = nullptr;  // First expression with no name, used for "Multiple expressions inside
                        // indices of complex expression in constraint" error

        std::string m_smtName;  // String name for write_var deduplication

    public:
        void addVarNamePart(AstSFormatF* const nodep, std::string&& name) {
            if (!m_nestedNameFormatp) {
                m_nestedNameFormatTopp = nodep;
                m_nestedNameFormatp = m_nestedNameFormatTopp;
            } else {
                m_nestedNameFormatp->prependExprsp(nodep);
            }
            m_nestedNameFormatp = nodep;

            m_smtName.insert(0, "." + name);
            // Some expressions have empty name which can cause some variables to have the same
            // name and only first one will be written
            if (name == "") {
                if (*m_firstExpressionInsideIndexPointerp) {
                    (*m_firstExpressionInsideIndexPointerp)
                        ->v3warn(
                            E_UNSUPPORTED,
                            "Unsupported: Multiple expressions inside indices of complex "
                            "expression in constraint\n"
                                << (*m_firstExpressionInsideIndexPointerp)->warnContextPrimary()
                                << nodep->warnOther() << "... Location of second expression\n"
                                << nodep->warnContextSecondary());
                }
                *m_firstExpressionInsideIndexPointerp = nodep;
            }
        }

        AstMemberRef* accessTree() { return m_topNestedArrayMemberRefp; }
        const std::string& smtName() { return m_smtName; }

        AstNodeStmt* makeWriteVarStmt(AstVar* varp, AstVar* genp) {
            AstCMethodHard* const methodp = new AstCMethodHard{
                varp->fileline(),
                new AstVarRef{varp->fileline(), VN_AS(genp->user2p(), NodeModule), genp,
                              VAccess::READWRITE},
                VCMethod::RANDOMIZER_WRITE_VAR};
            methodp->dtypeSetVoid();

            methodp->addPinsp(m_topNestedArrayMemberRefp);  // Variable

            const AstNodeDType* const dtypep = varp->dtypep();  // Width
            const size_t width = m_topNestedArrayMemberRefp->varp()->dtypep()->width();
            methodp->addPinsp(new AstConst{dtypep->fileline(), AstConst::Unsized64{}, width});

            methodp->addPinsp(m_nestedNameFormatTopp);  // Solver name
            m_nestedNameFormatp = nullptr;

            methodp->addPinsp(
                new AstConst{dtypep->fileline(), AstConst::Unsized64{}, 0});  // Dimension

            m_topNestedArrayMemberRefp = nullptr;
            return SmtUtil::makeRegistrationStmts(methodp);
        }

        AstNodeExpr* cloneName() { return m_nestedNameFormatTopp->cloneTree(false); }

        void error() {
            VL_DO_DANGLING(m_topNestedArrayMemberRefp->deleteTree(), m_topNestedArrayMemberRefp);
        }

        NestedAccessPath(AstMemberRef* topMemberRefp, AstNode** pointerToFirstExprp)
            : m_topNestedArrayMemberRefp{topMemberRefp}
            , m_firstExpressionInsideIndexPointerp{pointerToFirstExprp} {}
        ~NestedAccessPath() {
            if (m_nestedNameFormatp) {
                VL_DO_CLEAR(m_nestedNameFormatTopp->deleteTree(),
                            m_nestedNameFormatTopp = nullptr);
                m_nestedNameFormatp = nullptr;
            }
        }
    };
    NestedAccessPath* m_nestedAccessp = nullptr;  // Indicates state of nested access

    // Routes nested sub-objects with static rand vars when the outer class has none.
    AstVar* findStaticRandModeVarMember(AstClass* classp) const {
        while (true) {
            if (AstVar* const varp
                = VN_CAST(m_memberMap.findMember(classp, "__Vstaticrandmode"), Var)) {
                return varp;
            }
            AstClassExtends* const extendsp = classp->extendsp();
            if (!extendsp) return nullptr;
            classp = extendsp->classp();
        }
    }
    // Reference to the static rand_mode array of a static variable's own class, if any
    AstVarRef* newStaticRandModeRefp(const AstVar* varp) const {
        AstClass* const classp = VN_CAST(varp->user2p(), Class);
        AstVar* const modeVarp = varp->lifetime().isStatic() && classp
                                     ? findStaticRandModeVarMember(classp)
                                     : nullptr;
        if (!modeVarp) return nullptr;
        return new AstVarRef{varp->fileline(), VN_AS(modeVarp->user2p(), NodeModule), modeVarp,
                             VAccess::READ};
    }

    // True when the aggregate is reached through rand-qualified struct members only
    bool isRandQualifiedPath(const AstNodeExpr* nodep) {
        while (nodep) {
            if (const AstStructSel* const selp = VN_CAST(nodep, StructSel)) {
                if (VN_IS(selp->memberp()->parentp(), StructDType)
                    && !selp->memberp()->rand().isRandomizable()) {
                    return false;
                }
                nodep = selp->fromp();
            } else if (const AstArraySel* const selp = VN_CAST(nodep, ArraySel)) {
                nodep = selp->fromp();
            } else if (const AstDynArraySel* const selp = VN_CAST(nodep, DynArraySel)) {
                nodep = selp->fromp();
            } else if (const AstQueueSel* const selp = VN_CAST(nodep, QueueSel)) {
                nodep = selp->fromp();
            } else if (const AstCMethodHard* const methodp = VN_CAST(nodep, CMethodHard)) {
                nodep = methodp->fromp();
            } else {
                break;
            }
        }
        return true;
    }

    // IEEE 1800-2023 18.4: all rand members of a rand unpacked struct are solved
    // concurrently, so unreferenced rand members must still reach the solver.
    static void markStructConstrainedRandRecurse(AstNodeDType* const dtypep) {
        AstStructDType* const structp = VN_CAST(SmtUtil::arrayElementDTypep(dtypep), StructDType);
        if (!structp || structp->packed()) return;
        structp->markConstrainedRand(true);
        for (AstMemberDType* const memberp : structp->memberspList()) {
            // Non-rand members keep their value. TODO: randc members are solved as
            // plain rand (uniform); per-member cyclic state is not generated for structs.
            if (!memberp->rand().isRandomizable()) continue;
            memberp->markConstrainedRand(true);
            markStructConstrainedRandRecurse(memberp->subDTypep());
        }
    }

    // C++ initializer list of the recorded symbols
    static std::string constraintVarsList(const std::set<std::string>& vars) {
        std::string list = "{";
        for (const std::string& name : vars) {
            if (list.size() > 1) list += ", ";
            list += "\"" + name + "\"";
        }
        return list + "}";
    }

    static AstNodeExpr* getFromp(const AstNodeExpr* const nodep) {
        if (const AstDynArraySel* const selp = VN_CAST(nodep, DynArraySel)) return selp->fromp();
        if (const AstQueueSel* const selp = VN_CAST(nodep, QueueSel)) return selp->fromp();
        return getSelFromp(nodep);
    }
    // Element of a dynamic array or queue, counted from the front
    static bool isFrontElementSel(const AstNode* nodep) {
        if (const AstQueueSel* const selp = VN_CAST(nodep, QueueSel)) return !selp->fromBack();
        return VN_IS(nodep, DynArraySel);
    }
    static bool isSelOrMethod(const AstNode* nodep) {
        return VN_IS(nodep, StructSel) || VN_IS(nodep, DynArraySel) || VN_IS(nodep, QueueSel)
               || VN_IS(nodep, CMethodHard);
    }
    static bool isReduction(const AstCMethodHard* nodep) {
        return nodep->method() == VCMethod::ARRAY_R_SUM
               || nodep->method() == VCMethod::ARRAY_R_PRODUCT
               || nodep->method() == VCMethod::ARRAY_R_AND
               || nodep->method() == VCMethod::ARRAY_R_OR
               || nodep->method() == VCMethod::ARRAY_R_XOR;
    }
    // Reference to the size variable of the array arrp, or nullptr where its size is not solved:
    // a class's own array's, or one reached through handles in m_handleSizeRefsp
    AstNodeExpr* newSolvedSizeRefp(const AstNodeExpr* const arrp) const {
        FileLine* const fl = arrp->fileline();
        if (const AstVarRef* const refp = VN_CAST(arrp, VarRef)) {
            AstVar* const sizeVarp = VN_CAST(refp->varp()->user4p(), Var);
            if (!sizeVarp) return nullptr;
            return new AstVarRef{fl, VN_AS(sizeVarp->user2p(), NodeModule), sizeVarp,
                                 VAccess::READ};
        }
        if (!m_handleSizeRefsp || !SmtUtil::isHandleChain(arrp)) return nullptr;
        const AstMemberRef* const arrRefp = VN_AS(arrp, MemberRef);
        const std::string path = SmtUtil::buildMemberPath(arrRefp);
        if (!m_handleSizeRefsp->count(path.substr(0, path.size() - arrRefp->name().size())
                                      + SmtUtil::sizeVarName(arrRefp->varp()))) {
            return nullptr;
        }
        AstVar* const sizeVarp = VN_AS(arrRefp->varp()->user4p(), Var);
        AstMemberRef* const sizeRefp
            = new AstMemberRef{fl, arrRefp->fromp()->cloneTree(false), sizeVarp};
        sizeRefp->dtypeFrom(sizeVarp);
        return sizeRefp;
    }
    // Where the size of array arrp is solved, that it is the array's current one
    AstNodeExpr* newCurrentSizeEqp(AstNodeExpr* const arrp) const {
        AstNodeExpr* const sizeRefp = newSolvedSizeRefp(arrp);
        if (!sizeRefp) return nullptr;
        FileLine* const fl = arrp->fileline();
        AstCMethodHard* const currentp
            = new AstCMethodHard{fl, arrp->cloneTree(false), VCMethod::DYN_SIZE};
        currentp->dtypeFrom(sizeRefp);
        sizeRefp->user1(true);
        AstEq* const eqp = new AstEq{fl, currentp, sizeRefp};
        eqp->user1(true);
        return eqp;
    }
    // Otherwise, for a class's dynamic array or queue, that no randomize() with is solving
    // the size it resizes the array to: a state value
    AstNodeExpr* newNotResizingp(AstNodeExpr* const arrp) {
        AstVarRef* const varRefp = VN_CAST(arrp, VarRef);
        AstVar* const arrVarp = varRefp ? varRefp->varp() : VN_AS(arrp, MemberRef)->varp();
        AstNodeDType* const dtypep = arrVarp->dtypep()->skipRefp();
        if (!VN_IS(arrVarp->user2p(), Class)
            || !(VN_IS(dtypep, DynArrayDType) || VN_IS(dtypep, QueueDType))) {
            return nullptr;
        }
        AstVar* const bitVarp = SmtUtil::getCreateResizingVarp(m_memberMap, arrVarp);
        FileLine* const fl = arrp->fileline();
        if (varRefp) {
            return new AstLogNot{fl, new AstVarRef{fl, VN_AS(bitVarp->user2p(), NodeModule),
                                                   bitVarp, VAccess::READ}};
        }
        AstNodeExpr* const fromp = VN_AS(arrp, MemberRef)->fromp()->cloneTree(false);
        for (AstNodeExpr* chainp = fromp; chainp;
             chainp = VN_IS(chainp, MemberRef) ? VN_AS(chainp, MemberRef)->fromp() : nullptr) {
            chainp->user1(false);
        }
        AstMemberRef* const bitRefp = new AstMemberRef{fl, fromp, bitVarp};
        bitRefp->dtypeFrom(bitVarp);
        return new AstLogNot{fl, bitRefp};
    }
    // A reduction, or a random index into an array of structs, is expanded over the array's
    // current elements, so holds only where the array is not resized after this solve: where
    // the solved size is the current one, a condition true once the array is resized to it, and
    // false where sizes are solved, which the expansion must not constrain
    AstNodeExpr* newCurrentSizeCondp(AstNodeExpr* const exprp) {
        AstNodeExpr* condp = nullptr;
        std::set<std::string> arrays;  // Paths of the arrays conditioned on
        exprp->foreach([&](AstNodeExpr* const nodep) {
            AstNodeExpr* arrp = nullptr;
            if (const AstCMethodHard* const methodp = VN_CAST(nodep, CMethodHard)) {
                if (isReduction(methodp)) arrp = methodp->fromp();
            } else {
                const std::vector<AstNodeSel*> selps = randIndexesIntoStructs(nodep);
                if (!selps.empty()) arrp = selps.back()->fromp();
            }
            if (!arrp || !arrp->user1()) return;
            const AstMemberRef* const arrRefp = VN_CAST(arrp, MemberRef);
            if (!VN_IS(arrp, VarRef) && !SmtUtil::isHandleChain(arrp)) return;
            if (!arrays.insert(arrRefp ? SmtUtil::buildMemberPath(arrRefp) : arrp->name())
                     .second) {
                return;
            }
            AstNodeExpr* termp = newCurrentSizeEqp(arrp);
            if (!termp) termp = newNotResizingp(arrp);
            if (!termp) return;
            if (condp) {
                condp = new AstLogAnd{nodep->fileline(), condp, termp};
                condp->user1(true);
            } else {
                condp = termp;
            }
        });
        return condp;
    }

    static std::string extractSolveBeforeBaseName(const AstNodeExpr* exprp) {
        while (const AstNodeExpr* const fromp = getFromp(exprp)) exprp = fromp;
        if (const AstVarRef* const vrefp = VN_CAST(exprp, VarRef)) return vrefp->name();
        return "";
    }

    // Solver name of the element at index 'idxp' of the array named 'namep'. The index is
    // formatted as 32 bits, so as 8 hex digits.
    static AstNodeExpr* newElementNamep(FileLine* fl, AstNodeExpr* namep, AstNodeExpr* idxp) {
        AstNodeExpr* const idx32p
            = adjustWidth(fl, idxp->cloneTreePure(false), 32, VSigning::UNSIGNED);
        AstSFormatF* const hexp = new AstSFormatF{fl, "%x", false, idx32p};
        AstNodeExpr* const prefixp
            = new AstConcatN{fl, namep, new AstConst{fl, AstConst::String{}, "."}};
        return new AstConcatN{fl, prefixp, hexp};
    }

    // Solver name of the variable referenced by the selects and array elements in 'nodep'
    static AstNodeExpr* buildNamePrefix(FileLine* fl, const AstNodeExpr* const nodep) {
        if (const AstVarRef* const refp = VN_CAST(nodep, VarRef)) {
            return new AstConst{fl, AstConst::String{}, refp->name()};
        }

        // Empty if not rooted in a variable, as under an unsupported MemberRef reported below
        const AstNodeExpr* const fromp = getFromp(nodep);
        AstNodeExpr* const namep
            = fromp ? buildNamePrefix(fl, fromp) : new AstConst{fl, AstConst::String{}, ""};

        if (const AstStructSel* const selp = VN_CAST(nodep, StructSel)) {
            return new AstConcatN{fl, namep,
                                  new AstConst{fl, AstConst::String{}, "." + selp->name()}};
        } else if (VN_IS(nodep, MemberRef)) {
            // A member of a nested object, named as its references are (see buildMemberPath)
            if (VN_IS(fromp, VarRef) || VN_IS(fromp, MemberRef)) {
                return new AstConcatN{fl, namep,
                                      new AstConst{fl, AstConst::String{}, "." + nodep->name()}};
            }
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: Nested array element access in global constraint");
        } else if (const AstDynArraySel* const selp = VN_CAST(nodep, DynArraySel)) {
            return newElementNamep(fl, namep, selp->bitp());
        } else if (const AstQueueSel* const selp = VN_CAST(nodep, QueueSel)) {
            UASSERT_OBJ(!selp->fromBack(), selp, "Unexpected queue select from back");
            return newElementNamep(fl, namep, selp->bitp());
        } else if (VN_IS(nodep, CMethodHard)) {
            nodep->v3fatalSrc("Unexpected CMethodHard: " << nodep->prettyTypeNameQ());
        }
        return namep;
    }

    // Solver name of a solve-before variable reference, as a string expression.
    // Handles simple vars, struct selects, and array element selects (for foreach).
    static AstNodeExpr* buildPathExpr(FileLine* const fl, const AstNodeExpr* nodep,
                                      const std::string selName) {
        AstNodeExpr* const namep = buildNamePrefix(fl, nodep);
        if (selName.empty()) return namep;
        return new AstConcatN{fl, namep, new AstConst{fl, AstConst::String{}, "." + selName}};
    }

    // Helper: get fromp from MemberRef or StructSel
    static AstNodeExpr* getSelFromp(const AstNodeExpr* exprp) {
        if (const AstMemberRef* const memberRefp = VN_CAST(exprp, MemberRef))
            return memberRefp->fromp();
        if (const AstStructSel* const sp = VN_CAST(exprp, StructSel)) return sp->fromp();
        return nullptr;
    }

    // Solver name of a solve-before variable reference, as a string expression.
    // Returns nullptr for unsupported expression types.
    AstNodeExpr* buildSolveBeforeNameExpr(FileLine* fl, AstNodeExpr* exprp) {
        if (const AstVarRef* const varrefp = VN_CAST(exprp, VarRef)) {
            return new AstConst{fl, AstConst::String{}, varrefp->name()};
        }
        // Handle MemberRef or StructSel (V3Width converts MemberRef -> StructSel for structs)
        if (AstNodeExpr* const selFromp = getSelFromp(exprp)) {
            const std::string selName = exprp->name();
            // Check if fromp chain contains ArraySel (e.g., cfg[i].w)
            if (const AstArraySel* const arrSelp = VN_CAST(selFromp, ArraySel)) {
                std::string baseName;
                if (const AstVarRef* const vp = VN_CAST(arrSelp->fromp(), VarRef)) {
                    baseName = vp->name();
                } else if (const AstMemberRef* const memberRefp
                           = VN_CAST(arrSelp->fromp(), MemberRef)) {
                    baseName = SmtUtil::buildMemberPath(memberRefp);
                }
                if (baseName.empty()) return nullptr;
                return newElementNamep(fl, new AstConst{fl, AstConst::String{}, baseName},
                                       arrSelp->bitp());
            }
            // Static member path (obj.field)
            if (const AstVarRef* const vp = VN_CAST(selFromp, VarRef)) {
                return new AstConst{fl, AstConst::String{}, vp->name() + "." + selName};
            }
            if (VN_IS(selFromp, MemberRef) || VN_IS(selFromp, StructSel)
                || VN_IS(selFromp, DynArraySel) || VN_IS(selFromp, QueueSel)) {
                return buildPathExpr(fl, selFromp, selName);
            }
            return nullptr;
        }
        if (const AstCMethodHard* const methodp = VN_CAST(exprp, CMethodHard)) {
            if (methodp->method() == VCMethod::DYN_SIZE) {
                const AstVar* varp = nullptr;
                if (const AstVarRef* const varrefp = VN_CAST(methodp->fromp(), VarRef)) {
                    varp = varrefp->varp();
                } else if (const AstMemberRef* const memberp
                           = VN_CAST(methodp->fromp(), MemberRef)) {
                    const std::string path = SmtUtil::buildMemberPath(memberp);
                    return new AstConst{fl, AstConst::String{},
                                        path.substr(0, path.size() - memberp->name().size())
                                            + SmtUtil::sizeVarName(memberp->varp())};
                }
                if (varp) {
                    // The size may be introduced later by an inline constraint; the solver
                    // ignores the edge when no size variable is registered.
                    return new AstConst{fl, AstConst::String{}, SmtUtil::sizeVarName(varp)};
                }
            }
        }
        if (VN_IS(exprp, DynArraySel) || VN_IS(exprp, QueueSel)) {
            return buildPathExpr(fl, exprp, "");
        }
        const AstNodeSel* selp = VN_CAST(exprp, ArraySel);
        if (!selp) selp = VN_CAST(exprp, AssocSel);
        if (selp) {
            // arr[i] -> dynamic name
            std::string baseName;
            if (const AstVarRef* const vp = VN_CAST(selp->fromp(), VarRef)) {
                baseName = vp->name();
            } else if (const AstMemberRef* const memberRefp = VN_CAST(selp->fromp(), MemberRef)) {
                baseName = SmtUtil::buildMemberPath(memberRefp);
            }
            if (baseName.empty()) return nullptr;
            return newElementNamep(fl, new AstConst{fl, AstConst::String{}, baseName},
                                   selp->bitp());
        }
        // Packed struct member: SEL(ARRAYSEL(...)) -- bit select on array element.
        // Solver registers the whole element, so promote to array element level.
        if (const AstSel* const bitSelp = VN_CAST(exprp, Sel)) {
            return buildSolveBeforeNameExpr(fl, bitSelp->fromp());
        }
        return nullptr;
    }

    AstSFormatF* getConstFormat(AstNodeExpr* nodep) {
        return new AstSFormatF{nodep->fileline(), (nodep->width() & 3) ? "#b%b" : "#x%x", false,
                               nodep};
    }
    bool editFormat(AstNodeExpr* nodep) {
        if (nodep->user1()) return false;
        // Replace computable expression with SMT constant
        VNRelinker handle;
        nodep->unlinkFrBack(&handle);
        handle.relink(getConstFormat(nodep));
        return true;
    }
    AstNodeExpr* wrapWithCond(AstNodeExpr* const exprp, AstNodeExpr* const condp,
                              const int width) {
        if (condp) {
            FileLine* const flp = exprp->fileline();
            return new AstCond{
                flp, condp, exprp,
                getConstFormat(new AstConst{flp, AstConst::WidthedValue{}, width, 0})};
        }
        return exprp;
    }
    // Append an operand, as '%s' and argument, or if it is a format made here, as its text and
    // arguments: so a constraint is made as one format, not as a tree of them for V3Const to fold.
    // An array select keeps its operands' formats, which select chains are rewritten from.
    static void spliceOperand(std::string& fmt, AstNodeExpr*& argsp, AstNodeExpr* exprp,
                              bool splice) {
        AstSFormatF* const fmtp = splice ? VN_CAST(exprp, SFormatF) : nullptr;
        if (!fmtp) {
            fmt += "%s";
            argsp = AstNode::addNext(argsp, exprp);
            return;
        }
        fmt += fmtp->text();
        if (fmtp->exprsp()) {
            argsp = AstNode::addNext(argsp, fmtp->exprsp()->unlinkFrBackWithNext());
        }
        VL_DO_DANGLING(fmtp->deleteTree(), fmtp);
    }
    AstSFormatF* editSMT(AstNodeExpr* nodep, AstNodeExpr* lhsp = nullptr,
                         AstNodeExpr* rhsp = nullptr, AstNodeExpr* thsp = nullptr) {
        // Replace incomputable (result-dependent) expression with SMT expression
        const std::string smtExpr = nodep->emitSMT();  // Might need child width (AstExtend)
        if (smtExpr == "") {
            nodep->v3warn(E_UNSUPPORTED, "Unsupported expression inside constraint");
            return nullptr;
        }

        const int lhsWidth = lhsp ? lhsp->width() : 0;
        const int rhsWidth = rhsp ? rhsp->width() : 0;
        const int thsWidth = thsp ? thsp->width() : 0;
        AstNodeExpr* lhsCondp = nullptr;
        AstNodeExpr* rhsCondp = nullptr;
        AstNodeExpr* thsCondp = nullptr;

        if (lhsp) {
            VL_RESTORER(m_conditionp);
            m_conditionp = nullptr;
            lhsp = VN_AS(iterateSubtreeReturnEdits(lhsp->backp() ? lhsp->unlinkFrBack() : lhsp),
                         NodeExpr);
            lhsCondp = m_conditionp;
        }
        if (rhsp) {
            VL_RESTORER(m_conditionp);
            m_conditionp = nullptr;
            rhsp = VN_AS(iterateSubtreeReturnEdits(rhsp->backp() ? rhsp->unlinkFrBack() : rhsp),
                         NodeExpr);
            rhsCondp = m_conditionp;
        }
        if (thsp) {
            VL_RESTORER(m_conditionp);
            m_conditionp = nullptr;
            thsp = VN_AS(iterateSubtreeReturnEdits(thsp->backp() ? thsp->unlinkFrBack() : thsp),
                         NodeExpr);
            thsCondp = m_conditionp;
        }

        const bool splice = !VN_IS(nodep, NodeSel);
        std::string fmt;
        AstNodeExpr* argsp = nullptr;
        for (string::const_iterator pos = smtExpr.begin(); pos != smtExpr.end(); ++pos) {
            if (pos[0] != '%') {
                fmt += pos[0];
                continue;
            }
            ++pos;
            switch (pos[0]) {
            case '%': fmt += "%%"; break;
            case 'l':
                UASSERT_OBJ(lhsp, nodep, "emitSMT() references undef node");
                spliceOperand(fmt, argsp, wrapWithCond(lhsp, lhsCondp, lhsWidth), splice);
                lhsp = nullptr;
                break;
            case 'r':
                UASSERT_OBJ(rhsp, nodep, "emitSMT() references undef node");
                spliceOperand(fmt, argsp, wrapWithCond(rhsp, rhsCondp, rhsWidth), splice);
                rhsp = nullptr;
                break;
            case 't':
                UASSERT_OBJ(thsp, nodep, "emitSMT() references undef node");
                spliceOperand(fmt, argsp, wrapWithCond(thsp, thsCondp, thsWidth), splice);
                thsp = nullptr;
                break;
            default: nodep->v3fatalSrc("Unknown emitSMT format code: %" << pos[0]); break;
            }
        }
        UASSERT_OBJ(!lhsp, nodep, "Missing emitSMT %l for " << lhsp);
        UASSERT_OBJ(!rhsp, nodep, "Missing emitSMT %r for " << rhsp);
        UASSERT_OBJ(!thsp, nodep, "Missing emitSMT %t for " << thsp);
        AstSFormatF* const newp = new AstSFormatF{nodep->fileline(), fmt, false, argsp};

        nodep->replaceWith(newp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
        return newp;
    }

    AstNodeExpr* editSingle(FileLine* fl, AstNode* itemsp) {
        if (!itemsp) return nullptr;

        VL_RESTORER(m_wantSingle);
        m_wantSingle = true;

        {
            AstBegin* const tempp = SmtUtil::newItemsHolderp(fl, itemsp->unlinkFrBackWithNext());
            VL_DO_DANGLING(iterateAndNextNull(tempp->declsp()), itemsp);
            itemsp = tempp->declsp();
            if (itemsp) itemsp->unlinkFrBackWithNext();
            VL_DO_DANGLING(tempp->deleteTree(), tempp);
        }
        if (!itemsp) return nullptr;

        AstNodeExpr* const exprsp = VN_CAST(itemsp, NodeExpr);
        UASSERT_OBJ(exprsp, itemsp, "Single not expression?");

        if (!exprsp->nextp()) return exprsp;

        std::ostringstream fmt;
        fmt << "(bvand";
        for (AstNode* itemp = exprsp; itemp; itemp = itemp->nextp()) fmt << " %s";
        fmt << ')';
        return new AstSFormatF{fl, fmt.str(), false, exprsp};
    }

    static AstNodeExpr* newSel(FileLine* fl, AstNodeExpr* arrayp, AstNodeExpr* idxp) {
        // similar to V3WidthSel.cpp
        // skipRefp() unwraps typedef wrappers (AstRefDType) so the dtype kind
        // checks below recognize types spelled as `typedef <scalar> <name>[$]`.
        AstNodeDType* const arrDtp = arrayp->dtypep()->skipRefp();
        AstNodeExpr* selp = nullptr;
        if (VN_IS(arrDtp, DynArrayDType))
            selp = new AstDynArraySel{fl, arrayp, idxp};
        else if (VN_IS(arrDtp, QueueDType))
            selp = new AstQueueSel{fl, arrayp, idxp};
        else if (VN_IS(arrDtp, UnpackArrayDType))
            selp = new AstArraySel{fl, arrayp, idxp};
        else if (VN_IS(arrDtp, AssocArrayDType))
            selp = new AstAssocSel{fl, arrayp, idxp};
        else if (VN_IS(arrDtp, WildcardArrayDType))
            selp = new AstWildcardSel{fl, arrayp, idxp};
        UASSERT_OBJ(selp, arrayp, "Selecting from non-array?");
        return selp;
    }

    // Convert expression to target width using extend or truncate as needed
    static AstNodeExpr* adjustWidth(FileLine* fl, AstNodeExpr* exprp, int targetWidth,
                                    VSigning targetSigning) {
        const int exprWidth = exprp->width();
        if (targetWidth > exprWidth) {
            // Extend to match target width
            AstNodeExpr* const resultp = new AstExtend{fl, exprp, targetWidth};
            resultp->dtypeChgSigned(targetSigning);
            return resultp;
        } else if (targetWidth < exprWidth) {
            // Truncate to match target width
            AstNodeExpr* const resultp = new AstSel{fl, exprp, 0, targetWidth};
            resultp->dtypeChgSigned(targetSigning);
            return resultp;
        } else {
            // Width already matches
            return exprp;
        }
    }

    // Extract return expression from a simple function body, or nullptr if too complex.
    // Uses foreach to walk all assigns regardless of body organization (JumpBlock nesting etc.).
    // Takes the last assignment to the return variable -- the first is the initializer.
    AstNodeExpr* extractReturnExpr(AstFunc* funcp) {
        AstVar* const retVarp = funcp->fvarp();
        if (!retVarp) return nullptr;
        AstNodeExpr* retExprp = nullptr;
        int assignCount = 0;
        funcp->foreach([&](AstAssign* assignp) {
            AstVarRef* const lhsp = VN_CAST(assignp->lhsp(), VarRef);
            if (!lhsp || lhsp->varp() != retVarp) return;
            retExprp = assignp->rhsp();
            ++assignCount;
        });
        // Simple function: initializer + return (2) or just return (1)
        if (assignCount > 2 || !retExprp) return nullptr;
        return retExprp;
    }

    // Bottom-up user1 propagation on inlined expression tree
    void propagateUser1InlineRecurse(AstNodeExpr* nodep) {
        if (VN_IS(nodep, NodeVarRef)) {
            nodep->user1(VN_AS(nodep, NodeVarRef)->varp()->rand().isRandomizable());
            return;
        }
        if (VN_IS(nodep, Const)) {
            nodep->user1(false);
            return;
        }
        int anyChild = false;  // Used as bool
        if (AstNodeExpr* const cp = VN_CAST(nodep->op1p(), NodeExpr)) {
            propagateUser1InlineRecurse(cp);
            anyChild |= cp->user1();
        }
        if (AstNodeExpr* const cp = VN_CAST(nodep->op2p(), NodeExpr)) {
            propagateUser1InlineRecurse(cp);
            anyChild |= cp->user1();
        }
        if (AstNodeExpr* const cp = VN_CAST(nodep->op3p(), NodeExpr)) {
            propagateUser1InlineRecurse(cp);
            anyChild |= cp->user1();
        }
        if (AstNodeExpr* const cp = VN_CAST(nodep->op4p(), NodeExpr)) {
            propagateUser1InlineRecurse(cp);
            anyChild |= cp->user1();
        }
        nodep->user1(anyChild);
    }

    // Prepend the bucket preamble stmts stored on user3p by lowerDistConstraints to the
    // statements that will become the body of the generated AstForeach, so the per-element
    // bucket draw is evaluated in the same scope as its references.
    static AstNodeStmt* prependDistPreamble(AstConstraintForeach* nodep, AstNodeStmt* bodyp) {
        AstNodeStmt* const preamblep = VN_AS(nodep->user3p(), NodeStmt);
        if (!preamblep) return bodyp;
        nodep->user3p(nullptr);
        preamblep->addNext(bodyp);
        return preamblep;
    }

    // Constraint text over the elements of an array is built at run time, by a loop
    // appending to a string variable.

    // Variable the text is built in
    static AstVar* newTextVarp(AstNode* nodep) {
        AstVar* const varp = new AstVar{nodep->fileline(), VVarType::BLOCKTEMP, "__Vtext",
                                        nodep->findStringDType()};
        varp->lifetime(VLifetime::AUTOMATIC_EXPLICIT);
        return varp;
    }
    // Statement appending 'exprp' to the text in 'varp'
    static AstStmtExpr* newTextAppendp(FileLine* flp, AstVar* varp, AstNodeExpr* exprp) {
        AstCFuncHard* const callp = new AstCFuncHard{flp, VCFunction::STRING_APPEND,
                                                     new AstVarRef{flp, varp, VAccess::READWRITE}};
        callp->addPinsp(exprp);
        callp->dtypeSetVoid();
        return callp->makeStmt();
    }
    // Statement appending a space and the term 'termp' to the text in 'varp'
    static AstStmtExpr* newTermAppendp(FileLine* flp, AstVar* varp, AstNodeExpr* termp) {
        return newTextAppendp(
            flp, varp, new AstConcatN{flp, new AstConst{flp, AstConst::String{}, " "}, termp});
    }
    // The SMT operator 'op' applied to the terms in 'varp', or 'identity' if there are none
    static AstCond* newTextApplyp(FileLine* flp, AstVar* varp, const std::string& op,
                                  const std::string& identity) {
        AstNodeExpr* const isEmptyp = new AstEqN{flp, new AstVarRef{flp, varp, VAccess::READ},
                                                 new AstConst{flp, AstConst::String{}, ""}};
        AstNodeExpr* const openp
            = new AstConcatN{flp, new AstConst{flp, AstConst::String{}, "(" + op},
                             new AstVarRef{flp, varp, VAccess::READ}};
        AstNodeExpr* const appliedp
            = new AstConcatN{flp, openp, new AstConst{flp, AstConst::String{}, ")"}};
        return new AstCond{flp, isEmptyp, new AstConst{flp, AstConst::String{}, identity},
                           appliedp};
    }
    // The text 'resultp', after 'foreachp' built it in 'varp', starting from 'init'
    AstSFormatF* newTextBuildp(FileLine* flp, AstVar* varp, const std::string& init,
                               AstForeach* foreachp, AstNodeExpr* resultp) {
        AstBegin* const blockp
            = new AstBegin{flp, m_uniqueNames.get("__VrandBlock"), nullptr, true};
        blockp->addDeclsp(varp);
        blockp->addStmtsp(new AstAssign{flp, new AstVarRef{flp, varp, VAccess::WRITE},
                                        new AstConst{flp, AstConst::String{}, init}});
        blockp->addStmtsp(foreachp);
        return new AstSFormatF{flp, "%s", false, new AstExprStmt{flp, blockp, resultp}};
    }

    // True if the statement references an index variable of an enclosing
    // constraint-foreach. Such a statement must stay inside the loop body; hoisting
    // it out leaves a dangling reference once task inlining deletes the index.
    bool referencesForeachIdx(const AstNode* nodep) const {
        if (m_foreachIdxVars.empty()) return false;
        return nodep->exists(
            [&](const AstVarRef* refp) { return m_foreachIdxVars.count(refp->varp()) != 0; });
    }

    AstBegin* newInitBlockp(AstNodeFTask* const taskp) const {
        AstBegin* const blockp = new AstBegin{
            taskp->fileline(), m_uniqueNames.get("__Vconstraint_init"), nullptr, true};
        taskp->addStmtsp(blockp);
        return blockp;
    }

    // Place a solver-registration statement: into the enclosing foreach body when it
    // references an enclosing foreach index (so it is not hoisted out of the index's
    // scope), otherwise into the init block.
    void addRegistrationStmt(AstNodeStmt* const stmtp, AstBegin* const initp) {
        if (m_foreachBodyp && referencesForeachIdx(stmtp)) {
            // Appending to the body mid-iteration is safe: visit(AstNodeStmt) is a
            // no-op so the appended node is not re-processed, and prependDistPreamble()
            // correctly keeps it as a loop-body statement.
            m_foreachBodyp->addDeclsp(stmtp);
        } else {
            initp->addStmtsp(stmtp);
        }
    }

    // Create SFormatF for array dereference inside solver
    AstSFormatF* createSolverArrDerefp(FileLine* const fl, AstNodeExpr* const arrExprp,
                                       AstNodeExpr* const idxExprp) {
        AstNodeExpr* const argsp = AstNode::addNext(arrExprp, idxExprp);
        AstSFormatF* const formatp = new AstSFormatF{fl, "(select %s %s)", false, argsp};
        return formatp;
    }

    void setRandMode(AstVar* const varp, AstMemberRef* const memberRefp,
                     const std::string& smtName, const RandomizeMode& randMode,
                     AstBegin* const initp) {
        // A static's rand_mode is held by its class, a member's by its object
        AstNodeExpr* randModeArrayp = newStaticRandModeRefp(varp);
        if (!randModeArrayp) {
            UASSERT_OBJ(!varp->lifetime().isStatic(), varp, "No static rand_mode array");
            AstNodeModule* const varClassp = VN_AS(varp->user2p(), NodeModule);
            if (AstVar* const subRandModeVarp = RandModeVars::randModeVarp(varClassp)) {
                AstNodeExpr* const parentAccessp = memberRefp->fromp()->cloneTree(false);
                AstMemberRef* const randModeRefp
                    = new AstMemberRef{varp->fileline(), parentAccessp, subRandModeVarp};
                randModeRefp->dtypep(subRandModeVarp->dtypep());
                randModeArrayp = randModeRefp;
            }
        }
        if (randModeArrayp) {
            AstDynArraySel* const atp = new AstDynArraySel{
                varp->fileline(), randModeArrayp, new AstConst{varp->fileline(), randMode.index}};
            atp->dtypeSetUInt32();
            // rand_mode ON: clear disabled state
            AstCMethodHard* const enablep = new AstCMethodHard{
                varp->fileline(),
                new AstVarRef{varp->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                              VAccess::READWRITE},
                VCMethod::RANDOMIZER_CLEAR_VAR_DISABLED};
            enablep->dtypeSetVoid();
            AstNodeExpr* const nameExprp
                = m_nestedAccessp ? m_nestedAccessp->cloneName()
                                  : new AstSFormatF{varp->fileline(), smtName, false, nullptr};
            enablep->addPinsp(nameExprp);
            // rand_mode OFF: set disabled state
            AstCMethodHard* const disablep = new AstCMethodHard{
                varp->fileline(),
                new AstVarRef{varp->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                              VAccess::READWRITE},
                VCMethod::RANDOMIZER_SET_VAR_DISABLED};
            disablep->dtypeSetVoid();
            AstNodeExpr* const disnp = nameExprp->cloneTree(false);
            disablep->addPinsp(disnp);
            AstIf* const ifp
                = new AstIf{varp->fileline(), atp, enablep->makeStmt(), disablep->makeStmt()};
            addRegistrationStmt(ifp, initp);
        }
    }

    void markRandc(AstVar* const varp, const std::string& smtName, AstBegin* const initp) {
        AstCMethodHard* const markp = new AstCMethodHard{
            varp->fileline(),
            new AstVarRef{varp->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                          VAccess::READWRITE},
            VCMethod::RANDOMIZER_MARK_RANDC};
        markp->dtypeSetVoid();
        AstNodeExpr* const nameExprp
            = m_nestedAccessp ? m_nestedAccessp->cloneName()
                              : new AstSFormatF{varp->fileline(), smtName, false, nullptr};
        nameExprp->dtypep(varp->dtypep());
        markp->addPinsp(nameExprp);
        addRegistrationStmt(markp->makeStmt(), initp);
    }

    AstNodeModule* getLeftmostVarModulep(AstMemberRef* const memberRefp,
                                         AstVar* const varp) const {
        if (memberRefp) {
            // For memberRefp, find the leftmost varref to get the class
            AstNode* leftMostNodep = memberRefp->fromp();
            while (AstMemberRef* const nestedMemberRefp = VN_CAST(leftMostNodep, MemberRef)) {
                leftMostNodep = nestedMemberRefp->fromp();
            }
            if (AstNodeVarRef* const rootVarRefp = VN_CAST(leftMostNodep, NodeVarRef)) {
                return VN_AS(rootVarRefp->varp()->user2p(), NodeModule);
            }
            return VN_AS(memberRefp->user2p(), NodeModule);
        }
        return VN_AS(varp->user2p(), NodeModule);
    }
    // A static member of a class neither base nor derived of this class, e.g. of a rand
    // sub-object, so not of this object
    bool isForeignStatic(const AstVar* varp) const {
        const AstClass* const declClassp = VN_CAST(varp->user2p(), Class);
        return m_classp && varp->lifetime().isStatic() && declClassp
               && !AstClass::isClassRelated(m_classp, declClassp);
    }

    AstBegin* getInitp(AstVar* const varp, const bool perCall, AstNodeModule* const classp) const {
        if (m_inlineInitBlockp) return m_inlineInitBlockp;
        // Only this class's solver handles a foreign static; its own class still randomizes it
        if (!isForeignStatic(varp)) varp->user3(true);
        if (perCall) {
            // In the setup task, run by each randomize() of this class and the derived ones
            UASSERT_OBJ(m_constraintTaskp, varp, "No constraint setup task");
            return newInitBlockp(m_constraintTaskp);
        }
        AstNodeFTask* const taskp = VN_AS(m_memberMap.findMember(classp, "new"), NodeFTask);
        UASSERT_OBJ(taskp, classp, "No new() in class");
        return newInitBlockp(taskp);
    }

    // The dimension write_var registers varp with: its unpacked dimensions, or 1 for an
    // unpacked struct, whose members it registers in turn
    static uint32_t writeVarDimensions(AstVar* const varp) {
        AstStructDType* const structp = VN_CAST(varp->dtypeSkipRefp(), StructDType);
        if (structp && !structp->packed()) {
            markStructConstrainedRandRecurse(structp);
            return 1;
        }
        if (!varp->dtypeSkipRefp()->isNonPackedArray()) return 0;
        return varp->dtypep()->dimensions(false).second;
    }

    // The element of array varp at the indices idxVarps, a subarray if fewer than its dimensions
    AstNodeExpr* newElementp(AstVar* const varp, AstNodeModule* const classOrPackagep,
                             const std::vector<AstVar*>& idxVarps, const VAccess access) const {
        FileLine* const fl = varp->fileline();
        AstVarRef* const refp = new AstVarRef{fl, VN_AS(varp->user2p(), NodeModule), varp, access};
        refp->classOrPackagep(classOrPackagep);
        AstNodeExpr* exprp = refp;
        for (AstVar* const idxVarp : idxVarps) {
            exprp = newSel(fl, exprp, new AstVarRef{fl, idxVarp, VAccess::READ});
        }
        return exprp;
    }

    // Register the rand members of the object of array varp at the indices idxVarps, named
    // nameFmt formatted with the indices, then the member's name
    void createWriteVarForClassFields(AstClass* const elemClassp, const std::string& nameFmt,
                                      const std::vector<AstVar*>& idxVarps,
                                      AstNodeModule* const classOrPackagep, AstVar* const varp,
                                      AstIf* const ifNonNullp) const {
        FileLine* const fl = varp->fileline();
        // The registrations of the members classp declares
        const auto newRegistrationsp = [&](const AstClass* const classp) {
            AstNodeStmt* stmtsp = nullptr;
            for (AstNode* const mnodep : classp->memberspList()) {
                AstVar* const memberVarp = VN_CAST(mnodep, Var);
                if (!memberVarp || !memberVarp->rand().isRandomizable()) continue;
                AstNodeDType* const elemDtp = SmtUtil::arrayElementDTypep(memberVarp->dtypep());
                if (VN_IS(elemDtp, ClassRefDType)) continue;

                AstMemberRef* const memberRefp = new AstMemberRef{
                    fl, newElementp(varp, classOrPackagep, idxVarps, VAccess::WRITE), memberVarp};

                AstCMethodHard* const writeVarp
                    = new AstCMethodHard{fl,
                                         new AstVarRef{fl, VN_AS(m_genp->user2p(), NodeModule),
                                                       m_genp, VAccess::READWRITE},
                                         VCMethod::RANDOMIZER_WRITE_VAR};
                writeVarp->dtypeSetVoid();
                writeVarp->addPinsp(memberRefp);
                writeVarp->addPinsp(new AstConst{fl, AstConst::Unsized64{},
                                                 static_cast<uint64_t>(elemDtp->width())});
                AstNodeExpr* argsp = nullptr;
                for (AstVar* const idxVarp : idxVarps) {
                    argsp = AstNode::addNext(argsp, new AstVarRef{fl, idxVarp, VAccess::READ});
                }
                writeVarp->addPinsp(
                    new AstSFormatF{fl, nameFmt + "." + memberVarp->name(), false, argsp});
                writeVarp->addPinsp(
                    new AstConst{fl, AstConst::Unsized64{}, writeVarDimensions(memberVarp)});
                stmtsp = AstNode::addNext(stmtsp, SmtUtil::makeRegistrationStmts(writeVarp));
            }
            return stmtsp;
        };
        for (const AstClass* cp = elemClassp; cp;
             cp = cp->extendsp() ? cp->extendsp()->classp() : nullptr) {
            if (AstNodeStmt* const stmtsp = newRegistrationsp(cp)) ifNonNullp->addThensp(stmtsp);
        }
        // Those of a class derived from the elements' class, for an object of it
        for (AstClass* const derivedp : SmtUtil::derivedClassps(elemClassp)) {
            if (AstNodeStmt* const stmtsp = newRegistrationsp(derivedp)) {
                AstNodeExpr* const elemp
                    = newElementp(varp, classOrPackagep, idxVarps, VAccess::READ);
                ifNonNullp->addThensp(
                    new AstIf{fl, V3Randomize::newIsAp(derivedp, elemp), stmtsp});
            }
        }
    }

    // Loop over the elements of the dimension of array varp after the indices idxVarps, of type
    // dtypep, registering the members of the objects in them (see createWriteVarForClassFields)
    AstNodeStmt* newElementsLoopp(AstVar* const varp, AstClass* const elemClassp,
                                  AstNodeModule* const classOrPackagep,
                                  const AstNodeDType* const dtypep, const std::string& nameFmt,
                                  std::vector<AstVar*>& idxVarps, AstBegin* const initp) const {
        FileLine* const fl = varp->fileline();
        AstVar* const iterVarp = new AstVar{fl, VVarType::BLOCKTEMP, m_uniqueNames.get("__Vi"),
                                            varp->findUInt32DType()};
        iterVarp->funcLocal(true);
        iterVarp->lifetime(VLifetime::AUTOMATIC_EXPLICIT);
        // At the beginning, so declared before referenced
        initp->addDeclsp(iterVarp);
        AstNodeStmt* const stmtsp
            = new AstAssign{fl, new AstVarRef{fl, iterVarp, VAccess::WRITE}, new AstConst{fl, 0}};

        AstNodeExpr* sizep;
        if (const AstUnpackArrayDType* const adtypep = VN_CAST(dtypep, UnpackArrayDType)) {
            sizep = new AstConst{fl, static_cast<uint32_t>(adtypep->elementsConst())};
        } else {
            AstCMethodHard* const dynSizep = new AstCMethodHard{
                fl, newElementp(varp, classOrPackagep, idxVarps, VAccess::READ),
                VCMethod::DYN_SIZE, nullptr};
            dynSizep->dtypeSetUInt32();
            sizep = dynSizep;
        }
        AstLoop* const loopp = new AstLoop{fl};
        loopp->addStmtsp(new AstLoopTest{
            fl, loopp, new AstLt{fl, new AstVarRef{fl, iterVarp, VAccess::READ}, sizep}});

        // Associative array elements are reached by key, walked with first()/next()
        AstVar* idxVarp = iterVarp;
        AstCMethodHard* nextp = nullptr;
        if (const AstAssocArrayDType* const assocDtp = VN_CAST(dtypep, AssocArrayDType)) {
            idxVarp = new AstVar{fl, VVarType::BLOCKTEMP, m_uniqueNames.get("__Vk"),
                                 assocDtp->keyDTypep()};
            idxVarp->funcLocal(true);
            initp->addDeclsp(idxVarp);
            AstCMethodHard* const firstp = new AstCMethodHard{
                fl, newElementp(varp, classOrPackagep, idxVarps, VAccess::READ),
                VCMethod::ASSOC_FIRST, new AstVarRef{fl, idxVarp, VAccess::READWRITE}};
            firstp->dtypeSetInt();
            nextp = firstp->cloneTree(false);
            nextp->method(VCMethod::ASSOC_NEXT);
            stmtsp->addNext(firstp->makeStmt());
        }
        stmtsp->addNext(loopp);

        const std::string fmt
            = nameFmt + "."
              + (VN_IS(dtypep, UnpackArrayDType) ? "%0x"
                                                 : keyHexFormat(idxVarp->dtypep()->skipRefp()));
        idxVarps.push_back(idxVarp);
        const AstNodeDType* const subDtypep = dtypep->subDTypep()->skipRefp();
        if (VN_IS(subDtypep, ClassRefDType)) {
            AstIf* const ifNonNullp = new AstIf{
                fl,
                new AstNeq{fl, newElementp(varp, classOrPackagep, idxVarps, VAccess::READ),
                           new AstConst{fl, AstConst::Null{}}},
                nullptr};
            loopp->addStmtsp(ifNonNullp);
            createWriteVarForClassFields(elemClassp, fmt, idxVarps, classOrPackagep, varp,
                                         ifNonNullp);
        } else {
            loopp->addStmtsp(newElementsLoopp(varp, elemClassp, classOrPackagep, subDtypep, fmt,
                                              idxVarps, initp));
        }
        idxVarps.pop_back();

        loopp->addStmtsp(new AstAssign{
            fl, new AstVarRef{fl, iterVarp, VAccess::WRITE},
            new AstAdd{fl, new AstConst{fl, 1}, new AstVarRef{fl, iterVarp, VAccess::READ}}});
        if (nextp) loopp->addStmtsp(nextp->makeStmt());
        return stmtsp;
    }

    // Register the members of the objects in array varp, of any dimensions, each call
    void createSolverArrayHandle(AstVar* const varp, AstClassRefDType* elemClassRefDtp,
                                 AstNodeModule* const classOrPackagep, const std::string& smtName,
                                 AstBegin* const initp) const {
        FileLine* const fl = varp->fileline();
        std::vector<AstVar*> idxVarps;
        AstNodeStmt* const loopsp
            = newElementsLoopp(varp, elemClassRefDtp->classp(), classOrPackagep,
                               varp->dtypep()->skipRefp(), smtName, idxVarps, initp);
        varp->user3(true);
        // Register the elements of now, not of a previous randomize()
        AstCMethodHard* const forgetp = new AstCMethodHard{
            fl, new AstVarRef{fl, VN_AS(m_genp->user2p(), NodeModule), m_genp, VAccess::READWRITE},
            VCMethod::RANDOMIZER_FORGET_VARS, new AstConst{fl, AstConst::String{}, smtName + "."}};
        forgetp->dtypeSetVoid();
        initp->addStmtsp(forgetp->makeStmt());
        initp->addStmtsp(loopsp);
    }

    void createSolverVarHandle(AstVar* const varp, const bool structSelOrCMeth,
                               const bool isGlobalConstrained, const bool foreignStatic,
                               const RandomizeMode randMode, AstMemberRef* const memberRefp,
                               const std::string& smtName, AstNodeModule* const classOrPackagep,
                               AstNodeModule* const classp, AstBegin* initp) {
        // A sub-object's variable is registered only while the handles reaching it are set
        if (AstNodeExpr* const condp
            = memberRefp ? SmtUtil::newHandlesNotNullp(memberRefp) : nullptr) {
            AstBegin* const blockp = new AstBegin{varp->fileline(), "", nullptr, false};
            initp->addStmtsp(new AstIf{varp->fileline(), condp, blockp});
            initp = blockp;
        }
        const uint32_t unpackedDims = writeVarDimensions(varp);
        AstCMethodHard* const methodp = new AstCMethodHard{
            varp->fileline(),
            new AstVarRef{varp->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                          VAccess::READWRITE},
            VCMethod::RANDOMIZER_WRITE_VAR};
        methodp->dtypeSetVoid();
        if (memberRefp) {
            methodp->addPinsp(memberRefp);
        } else {
            AstVarRef* const varRefp
                = new AstVarRef{varp->fileline(), classp, varp, VAccess::WRITE};
            varRefp->classOrPackagep(classOrPackagep);
            methodp->addPinsp(varRefp);
        }
        const size_t width = SmtUtil::arrayElementDTypep(varp->dtypep())->width();
        methodp->addPinsp(new AstConst{varp->fileline(), AstConst::Unsized64{}, width});
        AstNodeExpr* const varnamep = new AstCExpr{varp->fileline(), AstCExpr::Pure{},
                                                   "\"" + smtName + "\"", varp->width()};
        varnamep->dtypep(varp->dtypep());
        methodp->addPinsp(varnamep);
        methodp->addPinsp(
            new AstConst{varp->dtypep()->fileline(), AstConst::Unsized64{}, unpackedDims});
        // The rand_mode of a globalConstrained sub-object member or of a foreign
        // static is not in this generator's rand_mode arrays
        const bool foreignMode = (isGlobalConstrained && memberRefp) || foreignStatic;
        if (randMode.usesMode && !foreignMode) {
            methodp->addPinsp(
                new AstConst{varp->fileline(), AstConst::Unsized64{}, randMode.index});
        }
        // A foreignMode variable with rand_mode is always registered (keeps it in the
        // solver for constraint evaluation), with its disabled state toggled so the
        // solver skips write-back when rand_mode is off.
        initp->addStmtsp(SmtUtil::makeRegistrationStmts(methodp));
        if (varp->lifetime().isStatic() && randMode.usesMode) {
            AstCMethodHard* const markp = new AstCMethodHard{
                varp->fileline(),
                new AstVarRef{varp->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                              VAccess::READWRITE},
                VCMethod::RANDOMIZER_MARK_VAR_STATIC};
            AstNodeExpr* const namep = new AstCExpr{varp->fileline(), AstCExpr::Pure{},
                                                    "\"" + smtName + "\"", varp->width()};
            namep->dtypep(varp->dtypep());
            markp->addPinsp(namep);
            markp->dtypeSetVoid();
            initp->addStmtsp(markp->makeStmt());
        }
        if (foreignMode && randMode.usesMode) {
            setRandMode(varp, memberRefp, smtName, randMode, initp);
        }
        // If randc, also emit markRandc() for cyclic tracking
        if (varp->isRandC()) markRandc(varp, smtName, initp);
    }

    AstNodeExpr* createVarExprp(AstNodeVarRef* nodep, const RandomizeMode randMode,
                                const std::string& smtName, const bool isGlobalConstrained,
                                AstMemberRef* memberRefp, AstVar* const varp) {
        // Use AstSFormatF (not AstConst{String}) to prevent editFormat/V3Const
        // from reformatting the SMT variable name into a hex literal
        AstNodeExpr* exprp = new AstSFormatF{
            nodep->fileline(), m_nestedAccessp ? nodep->name() : smtName, false, nullptr};
        // The randomizer keeps a variable registered with its rand_mode off at its value. Only
        // a sub-object member, or an array whose elements need not exist (as a missing key
        // reads as the default), has its value put in the text.
        const AstNodeDType* dtypep = varp->dtypep()->skipRefp();
        while (const AstUnpackArrayDType* const arrayp = VN_CAST(dtypep, UnpackArrayDType)) {
            dtypep = arrayp->subDTypep()->skipRefp();
        }
        if (!randMode.usesMode || (!memberRefp && !dtypep->isNonPackedArray())) {
            // Global constraints keep nodep alive for write_var processing
            if (!isGlobalConstrained) VL_DO_DANGLING(pushDeletep(nodep), nodep);
            return exprp;
        }

        // Get const format, using memberRefp if available for correct width/value
        AstNodeExpr* constFormatp
            = memberRefp ? getConstFormat(memberRefp->cloneTree(false)) : getConstFormat(nodep);

        // Static rand vars route through the var's owning class's static array
        // (may differ from m_classp when the rand var lives in a sub-object).
        AstNodeExpr* randModeAccessp = newStaticRandModeRefp(varp);
        if (!randModeAccessp && memberRefp) {
            AstNodeModule* const varClassp = VN_AS(varp->user2p(), NodeModule);
            AstVar* const effectiveRandModeVarp = RandModeVars::randModeVarp(varClassp);
            if (effectiveRandModeVarp) {
                // Member's class has randmode, use it
                AstNodeExpr* parentAccessp = memberRefp->fromp()->cloneTree(false);
                AstMemberRef* randModeRefp
                    = new AstMemberRef{varp->fileline(), parentAccessp, effectiveRandModeVarp};
                randModeRefp->dtypep(effectiveRandModeVarp->dtypep());
                randModeAccessp = randModeRefp;
            } else {
                // Member's class has no randmode, use current scope's randmode
                UASSERT_OBJ(m_randModeVarp, nodep, "No m_randModeVarp");
                randModeAccessp
                    = new AstVarRef{varp->fileline(), VN_AS(m_randModeVarp->user2p(), NodeModule),
                                    m_randModeVarp, VAccess::READ};
            }
        } else if (!randModeAccessp) {
            UASSERT_OBJ(m_randModeVarp, nodep, "No m_randModeVarp");
            randModeAccessp
                = new AstVarRef{varp->fileline(), VN_AS(m_randModeVarp->user2p(), NodeModule),
                                m_randModeVarp, VAccess::READ};
        }

        AstDynArraySel* const atp = new AstDynArraySel{
            nodep->fileline(), randModeAccessp, new AstConst{nodep->fileline(), randMode.index}};
        atp->dtypeSetUInt32();
        exprp = new AstCond{varp->fileline(), atp, exprp, constFormatp};
        exprp->user1(true);  // Mark as formatted
        return exprp;
    }

    // Element of a dynamic array or queue, counted from the front
    void visitElementSel(AstNodeSel* nodep) {
        if (editFormat(nodep)) return;
        if (lowerRandIndexIntoStruct(nodep)) return;
        FileLine* const fl = nodep->fileline();

        addStringNamePart(nodep->bitp(), "%x");
        const bool indexIsRand = nodep->bitp()->exists([](const AstNodeVarRef* const vrefp) {
            return vrefp->varp()->rand().isRandomizable();
        });
        if (nodep->fromp()->user1()) {
            // Queue/dynamic element: pre-edit clone for the rand_mode hoist, non-rand index
            // only. A std::randomize() with-clause argument carries no rand qualifier of its
            // own but is still part of the solve.
            {
                const AstNode* const basep = nodep->baseFromp(true);
                if (basep->name() == "__Vthis"
                    && VN_AS(basep->backp(), MemberRef)->varp()->isRand()) {
                    nodep->fromp()->v3warn(E_UNSUPPORTED,
                                           "Unsupported: Complex expression captured from "
                                           "current scope with randomized variable");
                    return;
                }
            }
            AstNodeExpr* const origp = indexIsRand ? nullptr : nodep->cloneTree(false);
            const AstVarRef* const baseRefp
                = m_structSel ? VN_CAST(nodep->fromp()->baseFromp(true), VarRef) : nullptr;
            if (baseRefp && VN_IS(nodep->bitp(), Const)
                && VN_IS(baseRefp->varp()->dtypep()->skipRefp(), DynArrayDType)
                && m_prepareConstrainedArraysp) {
                AstNodeExpr* const indexp = nodep->bitp()->cloneTreePure(false);
                AstNodeExpr* const arrayp = nodep->fromp()->cloneTreePure(false);
                AstCMethodHard* const currentSizep
                    = new AstCMethodHard{fl, arrayp->cloneTreePure(false), VCMethod::DYN_SIZE};
                currentSizep->dtypeSetInt();
                AstNodeExpr* const inRangeRequiredp = new AstLogAnd{
                    fl,
                    new AstLteS{fl, new AstConst{fl, AstConst::WidthedValue{}, indexp->width(), 0},
                                indexp->cloneTreePure(false)},
                    new AstGteS{fl, indexp->cloneTreePure(false), currentSizep}};
                AstCMethodHard* const resizep = new AstCMethodHard{
                    fl, arrayp, VCMethod::DYN_RESIZE, new AstAdd{fl, indexp, new AstConst{fl, 1}}};
                resizep->dtypeSetVoid();
                m_prepareConstrainedArraysp->addStmtsp(
                    new AstIf{fl, inRangeRequiredp, resizep->makeStmt()});
            }
            AstCMethodHard* const sizep
                = m_structSel ? new AstCMethodHard{fl, nodep->fromp()->cloneTreePure(false),
                                                   VCMethod::DYN_SIZE}
                              : nullptr;
            AstNodeExpr* const originalBitp = nodep->bitp();
            iterateChildren(nodep);
            AstNodeExpr* const bitp = nodep->bitp()->unlinkFrBack();
            AstSFormatF* newp;
            if (m_structSel) {
                if (AstSFormatF* const sformatfp = VN_CAST(bitp, SFormatF)) {
                    sformatfp->name("%x");
                }
                AstNodeExpr* const argsp = AstNode::addNext(nodep->fromp()->unlinkFrBack(), bitp);
                sizep->dtypeSetInt();
                AstLogAnd* const condp = new AstLogAnd{
                    fl,
                    new AstLteS{
                        fl, new AstConst{fl, AstConst::WidthedValue{}, originalBitp->width(), 0},
                        originalBitp->cloneTreePure(false)},
                    new AstLtS{fl, originalBitp->cloneTreePure(false), sizep}};
                m_conditionp = m_conditionp ? new AstLogAnd{fl, m_conditionp, condp} : condp;
                newp = new AstSFormatF{fl, "%s.%s", false, argsp};
            } else {
                newp = createSolverArrDerefp(fl, nodep->fromp()->unlinkFrBack(), bitp);
            }
            nodep->replaceWith(newp);
            VL_DO_DANGLING(pushDeletep(nodep), nodep);
            if (origp && !hoistRandModeOverSelectAndMember(newp, origp)) {
                VL_DO_DANGLING(origp->deleteTree(), origp);
            }

        } else if (indexIsRand) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: Randomization of an index to a non-random variable");

        } else {
            nodep->user1(false);
            UASSERT_OBJ(editFormat(nodep), nodep,
                        "editFormat should return true when user1 is false");
        }
    }

    // VISITORS
    void visit(AstNodeVarRef* nodep) override {
        AstVar* varp = nodep->varp();
        if (varp->user4p()) {
            bool isSizeRef = false;
            if (AstCMethodHard* const methodp = VN_CAST(nodep->backp(), CMethodHard)) {
                if (methodp->method() == VCMethod::ASSOC_SIZE
                    || methodp->method() == VCMethod::DYN_SIZE) {
                    isSizeRef = true;
                }
            }
            if (!isSizeRef && m_sizeConstrainedArraysp) { m_sizeConstrainedArraysp->insert(varp); }
        }

        // Check if this variable is marked as globally constrained
        const bool isGlobalConstrained = nodep->varp()->globalConstrained();

        AstMemberRef* memberRefp = nullptr;
        bool structSelOrCMeth = false;
        // Set below only when narrowing to one struct field/array element;
        // staying null means "check varp's own type" (see its use further down).
        AstNodeDType* selectedDtypep = nullptr;
        std::string smtName;
        if (m_nestedAccessp) {
            m_nestedAccessp->addVarNamePart(
                new AstSFormatF{varp->fileline(), nodep->name(), false, nullptr}, nodep->name());
            smtName = m_nestedAccessp->smtName();
            memberRefp = m_nestedAccessp->accessTree();
        } else if (VN_IS(nodep->backp(), MemberRef)) {
            // Build complete path from topmost MemberRef
            AstNode* topMemberRefp = nodep->backp();
            while (VN_IS(topMemberRefp->backp(), MemberRef)) {
                topMemberRefp = topMemberRefp->backp();
            }
            memberRefp = VN_AS(topMemberRefp, MemberRef)->cloneTree(false);
            smtName = SmtUtil::buildMemberPath(memberRefp);
        } else if (nodep == m_assocFromp) {
            // An associative array's elements, which may change between randomize() calls
            structSelOrCMeth = true;
            selectedDtypep = varp->dtypep()->skipRefp()->subDTypep();
            smtName = nodep->name();
        } else if (isSelOrMethod(nodep->backp())) {
            // Build complete path for topmost StructSel, element select or CMethodHard
            AstNode* topNodep = nodep->backp();
            while (isSelOrMethod(topNodep->backp())) topNodep = topNodep->backp();

            structSelOrCMeth = true;
            selectedDtypep = VN_AS(topNodep, NodeExpr)->dtypep();

            memberRefp = VN_CAST(topNodep, MemberRef);
            if (memberRefp) smtName = SmtUtil::buildMemberPath(memberRefp);

            // Above functions returned empty string, unrecognized node type,
            // Using nodep->name();
            if (smtName == "") smtName = nodep->name();
        } else {
            // No MemberRef, StructSel, element select or CMethodHard: just variable name
            smtName = nodep->name();
        }
        // Recorded so the runtime can tell constraints naming only randc variables apart
        // (#8058). A name matching no registered variable, as a nested access path formatted
        // at runtime does, must be taken as a non-randc variable, so its constraint is never
        // randc-only.
        UASSERT_OBJ(m_constraintVarsp, nodep,
                    "Variable reference outside a constraint expression");
        if (nodep->user1()) m_constraintVarsp->insert(smtName);

        if (memberRefp) varp = memberRefp->varp();
        // The SMT translation assumes bit-vector operands and does not
        // type-check; embedding a real value produces a malformed width.
        // Check the selected field/element's type, not the whole
        // struct/array's -- a real sibling field elsewhere is irrelevant.
        if (SmtUtil::dtypeContainsReal(structSelOrCMeth ? selectedDtypep : varp->dtypep())) {
            nodep->v3warn(E_UNSUPPORTED, "Unsupported: real value in this constraint expression");
            return;
        }
        AstNodeModule* const classOrPackagep = nodep->classOrPackagep();
        const RandomizeMode randMode = {.asUQuad = varp->user1()};
        const bool foreignStatic = !memberRefp && isForeignStatic(varp);
        // Unless reached through rand class handles, a foreign static is a state variable
        // even when its rand_mode is used
        if ((!randMode.usesMode || foreignStatic) && editFormat(nodep)) return;

        VNRelinker relinker;
        nodep->unlinkFrBack(&relinker);
        AstNodeExpr* const exprp
            = createVarExprp(nodep, randMode, smtName, isGlobalConstrained, memberRefp, varp);
        relinker.relink(exprp);

        // The objects of an array, of any dimensions
        AstClassRefDType* const elemClassRefDtp
            = varp->dtypep()->skipRefp()->isNonPackedArray()
                  ? VN_CAST(SmtUtil::arrayElementDTypep(varp->dtypep()), ClassRefDType)
                  : nullptr;
        const bool objArrayHandle = !m_nestedAccessp && elemClassRefDtp && !memberRefp;

        // What a member select, element select or object array reaches, and a foreign static's
        // rand_mode, may change between calls, so they are registered on each call
        const bool perCall = memberRefp || structSelOrCMeth || foreignStatic || objArrayHandle;
        // Inline 'with' dedups per function (own solver), and a per-call registration per
        // constraint, in whose setup task it is. Global refs key on the full path (so same-type
        // sub-objects c1.x, c2.x stay distinct); a plain class-level variable keys on user3().
        const bool perInstance = m_inlineInitBlockp || perCall;
        const bool perClass = isGlobalConstrained;
        const bool alreadyWritten = perInstance ? m_inlineWrittenVars.count(smtName) > 0
                                    : perClass  ? m_writtenVars.count(smtName) > 0
                                                : varp->user3();
        if (!alreadyWritten) {
            // Track this variable path as written
            if (perInstance) {
                m_inlineWrittenVars.insert(smtName);
            } else if (perClass) {
                m_writtenVars.insert(smtName);
            }
            // For global constraints, delete nodep after processing
            if (isGlobalConstrained && !nodep->backp()) VL_DO_DANGLING(pushDeletep(nodep), nodep);

            AstNodeModule* const classp
                = foreignStatic ? m_classp : getLeftmostVarModulep(memberRefp, varp);
            AstBegin* const initp = getInitp(varp, perCall, classp);
            if (m_nestedAccessp) {
                AstNodeStmt* const writeVarStmtp = m_nestedAccessp->makeWriteVarStmt(varp, m_genp);
                addRegistrationStmt(writeVarStmtp, initp);
                if (isGlobalConstrained && memberRefp && randMode.usesMode) {
                    setRandMode(varp, memberRefp, smtName, randMode, initp);
                }
                // If randc, also emit markRandc() for cyclic tracking
                if (varp->isRandC()) markRandc(varp, smtName, initp);
            } else if (objArrayHandle) {
                createSolverArrayHandle(varp, elemClassRefDtp, classOrPackagep, smtName, initp);
            } else {
                createSolverVarHandle(varp, structSelOrCMeth, isGlobalConstrained, foreignStatic,
                                      randMode, memberRefp, smtName, classOrPackagep, classp,
                                      initp);
            }
        } else {
            // Variable already written, clean up cloned memberRefp if any
            if (memberRefp) VL_DO_DANGLING(memberRefp->deleteTree(), memberRefp);
            // Delete nodep if it's a global constraint (not deleted yet)
            if (isGlobalConstrained && !nodep->backp()) VL_DO_DANGLING(pushDeletep(nodep), nodep);
        }
        if (m_nestedAccessp) { VL_DO_DANGLING(delete m_nestedAccessp, m_nestedAccessp); }
    }
    // Build popcount expansion: (x & 1) + ((x & 2) >> 1) + ...
    // argp is consumed; caller must clone if reusing.
    AstNodeExpr* buildCountOnesExpansion(FileLine* fl, AstNodeExpr* argp) {
        const V3Number numOne{fl, argp->width(), 1};
        AstNodeExpr* sump = new AstAnd{fl, argp, new AstConst{fl, numOne}};
        sump->user1(true);
        for (int i = 1; i < argp->width(); i++) {
            V3Number numBitMask{fl, argp->width(), 0};
            numBitMask.setBit(i, 1);
            AstAnd* const andp
                = new AstAnd{fl, argp->cloneTreePure(false), new AstConst{fl, numBitMask}};
            andp->user1(true);
            AstShiftR* const shiftp
                = new AstShiftR{fl, andp,
                                new AstConst{fl, AstConst::WidthedValue{}, argp->width(),
                                             static_cast<uint32_t>(i)}};
            shiftp->user1(true);
            sump = new AstAdd{fl, sump, shiftp};
            sump->user1(true);
        }
        return sump;
    }

    void visit(AstCountOnes* nodep) override {
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        AstNodeExpr* sump = buildCountOnesExpansion(fl, argp);
        sump = adjustWidth(fl, sump, nodep->width(), nodep->dtypep()->numeric());
        sump->user1(true);
        nodep->replaceWith(sump);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(sump);
    }
    void visit(AstRedXor* nodep) override {
        if (editFormat(nodep)) return;

        // Build popcount expansion: (extract x 1 1) ^ (extract x 2 2) ^ ...
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();

        AstNodeExpr* redxorp = new AstSel{fl, argp, 0, 1};
        redxorp->user1(true);
        for (int i = 1; i < argp->width(); i++) {
            AstSel* const selp = new AstSel{fl, argp->cloneTreePure(false), i, 1};
            selp->user1(true);

            redxorp = new AstXor{fl, redxorp, selp};
            redxorp->user1(true);
        }

        nodep->replaceWith(redxorp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(redxorp);
    }
    void visit(AstRedAnd* nodep) override {
        if (editFormat(nodep)) return;
        // Convert to (~x == 0)
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const V3Number numZero{fl, argp->width(), 0};
        AstNodeExpr* const negp = new AstNot{fl, argp};
        negp->user1(true);
        AstNodeExpr* const eqp = new AstEq{fl, negp, new AstConst{fl, numZero}};
        eqp->user1(true);
        nodep->replaceWith(eqp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(eqp);
    }
    void visit(AstRedOr* nodep) override {
        if (editFormat(nodep)) return;
        // Convert to (x != 0)
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const V3Number numZero{fl, argp->width(), 0};
        AstNodeExpr* const neqp = new AstNeq{fl, argp, new AstConst{fl, numZero}};
        neqp->user1(true);
        nodep->replaceWith(neqp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(neqp);
    }
    void visit(AstOneHot* nodep) override {
        if (editFormat(nodep)) return;
        // $onehot(x) = (x != 0) && ((x & (x-1)) == 0)
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const int w = argp->width();

        const V3Number numZero{fl, w, 0};
        AstNeq* const neZerop
            = new AstNeq{fl, argp->cloneTreePure(false), new AstConst{fl, numZero}};
        neZerop->user1(true);

        const V3Number numOne{fl, w, 1};
        AstSub* const subp = new AstSub{fl, argp->cloneTreePure(false), new AstConst{fl, numOne}};
        subp->user1(true);

        AstAnd* const andp = new AstAnd{fl, argp, subp};
        andp->user1(true);

        const V3Number numZero2{fl, w, 0};
        AstEq* const eqZerop = new AstEq{fl, andp, new AstConst{fl, numZero2}};
        eqZerop->user1(true);

        AstLogAnd* const resultp = new AstLogAnd{fl, neZerop, eqZerop};
        resultp->user1(true);

        nodep->replaceWith(resultp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(resultp);
    }
    void visit(AstOneHot0* nodep) override {
        if (editFormat(nodep)) return;
        // $onehot0(x) = (x & (x-1)) == 0
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const int w = argp->width();

        const V3Number numOne{fl, w, 1};
        AstSub* const subp = new AstSub{fl, argp->cloneTreePure(false), new AstConst{fl, numOne}};
        subp->dtypeFrom(argp);
        subp->user1(true);

        AstAnd* const andp = new AstAnd{fl, argp, subp};
        andp->dtypeFrom(argp);
        andp->user1(true);

        const V3Number numZero{fl, w, 0};
        AstEq* const eqp = new AstEq{fl, andp, new AstConst{fl, numZero}};
        eqp->user1(true);

        nodep->replaceWith(eqp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(eqp);
    }
    void visit(AstCountBits* nodep) override {
        if (editFormat(nodep)) return;
        FileLine* const fl = nodep->fileline();

        bool countOnes = false;
        bool countZeros = false;
        for (AstNodeExpr* ctrlp : {nodep->rhsp(), nodep->thsp(), nodep->fhsp()}) {
            const AstConst* const cp = VN_CAST(ctrlp, Const);
            if (!cp) {
                nodep->v3warn(E_UNSUPPORTED,
                              "Unsupported: non-constant control in $countbits inside constraint");
                AstConst* const zerop
                    = new AstConst{fl, AstConst::WidthedValue{}, nodep->width(), 0U};
                nodep->replaceWith(zerop);
                VL_DO_DANGLING(nodep->deleteTree(), nodep);
                return;
            }
            if (cp->num().bitIs1(0) && !countOnes)
                countOnes = true;
            else if (cp->num().bitIs0(0) && !countZeros)
                countZeros = true;
        }

        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const int argWidth = argp->width();
        AstNodeExpr* sump = nullptr;
        if (countOnes && countZeros) {
            // ones + zeros = width for 2-state types
            sump = new AstConst{fl, AstConst::WidthedValue{}, nodep->width(), (uint32_t)argWidth};
            VL_DO_DANGLING(argp->deleteTree(), argp);
        } else if (countOnes) {
            sump = buildCountOnesExpansion(fl, argp);
        } else if (countZeros) {
            // width - countones(x)
            AstNodeExpr* const onesCountp = buildCountOnesExpansion(fl, argp);
            const V3Number widthVal{nodep, onesCountp->width(), (uint32_t)argWidth};
            sump = new AstSub{fl, new AstConst{fl, widthVal}, onesCountp};
            sump->user1(true);
        } else {
            sump = new AstConst{fl, AstConst::WidthedValue{}, nodep->width(), 0U};
            VL_DO_DANGLING(argp->deleteTree(), argp);
        }

        sump = adjustWidth(fl, sump, nodep->width(), nodep->dtypep()->numeric());
        sump->user1(true);

        nodep->replaceWith(sump);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(sump);
    }
    void visit(AstCLog2* nodep) override {
        if (editFormat(nodep)) return;
        // $clog2(x): ITE chain (x<=1)?0 : (x<=2)?1 : ... : argWidth
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const argp = nodep->lhsp()->unlinkFrBack();
        const int argWidth = argp->width();
        const int resultWidth = nodep->width();

        AstNodeExpr* resultp
            = new AstConst{fl, AstConst::WidthedValue{}, resultWidth, (uint32_t)argWidth};

        for (int k = argWidth - 1; k >= 0; k--) {
            V3Number threshold{fl, argWidth, 0};
            if (k < 32)
                threshold.setLong(1ULL << k);
            else
                threshold.setBit(k, 1);

            AstLte* const ltep
                = new AstLte{fl, argp->cloneTreePure(false), new AstConst{fl, threshold}};
            ltep->user1(true);

            AstConst* const valuep
                = new AstConst{fl, AstConst::WidthedValue{}, resultWidth, (uint32_t)k};

            resultp = new AstCond{fl, ltep, valuep, resultp};
            resultp->dtypeChgSigned(VSigning::SIGNED);
            resultp->user1(true);
        }

        VL_DO_DANGLING(argp->deleteTree(), argp);
        nodep->replaceWith(resultp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        iterate(resultp);
    }
    void visit(AstIsUnbounded* nodep) override {
        // Only true for the literal '$' token, never a real expression, so
        // this always folds to false. It has no runtime implementation of
        // its own, so it must be substituted now rather than left for later.
        nodep->v3warn(CONSTRAINTIGN,
                      "Unsupported: $isunbounded() in a constraint, treating as constant");
        AstConst* const zerop = new AstConst{nodep->fileline(), AstConst::BitFalse{}};
        nodep->replaceWith(zerop);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        // So the constant is rendered as an SMT literal like every other
        // folded constant here, instead of being left behind unconverted.
        iterate(zerop);
    }
    void handlePow(AstNodeBiop* nodep) {
        if (AstConst* const exponentp = VN_CAST(nodep->rhsp(), Const)) {
            FileLine* const fl = nodep->fileline();
            AstNodeExpr* const basep = nodep->lhsp();
            const V3Number numOne{nodep, basep->width(), 1};
            AstNodeExpr* powerp = new AstConst{fl, numOne};
            const bool baseSigned = VN_IS(nodep, PowSS) || VN_IS(nodep, PowSU);
            const int32_t exponent = baseSigned ? exponentp->toSInt() : exponentp->toUInt();
            if (exponent > 0) {
                for (int32_t i = 0; i < exponent; i++) {
                    if (baseSigned) {
                        powerp = new AstMulS{fl, powerp, basep->cloneTreePure(false)};
                    } else {
                        powerp = new AstMul{fl, powerp, basep->cloneTreePure(false)};
                    }
                    powerp->user1(true);
                }
            } else if (exponent < 0) {
                // Limit chain of divisions to max 2, because operations are on integers.
                // Two divisions are needed to preserve the sign.
                if (baseSigned) {
                    powerp = new AstDivS{fl, powerp, basep->cloneTreePure(false)};
                    powerp->user1(true);
                    powerp = new AstDivS{fl, powerp, basep->cloneTreePure(false)};
                    powerp->user1(true);
                } else {
                    powerp = new AstDiv{fl, powerp, basep->cloneTreePure(false)};
                    powerp->user1(true);
                }
            }
            nodep->replaceWith(powerp);
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            iterate(powerp);
        } else if (const AstConst* const basep = VN_CAST(nodep->lhsp(), Const)) {
            if (basep->num().toUInt() == 2) {
                // Non-constant exponent, base == 2: transform to shift-based SMT expression.
                // AstPow/AstPowSU (unsigned exponent): 2**n -> 1<<n
                // AstPowSS/AstPowUS (signed exponent): 2**n -> n>=0 ? 1<<n : 0
                // IEEE 1800-2023 ss11.4.3: integer base with negative exponent gives 0,
                // which ShiftL cannot represent; use SMT ite (AstCond -> bvsge + bvshl).
                FileLine* const fl = nodep->fileline();
                AstNodeExpr* const rhsp = nodep->rhsp()->unlinkFrBack();
                const int width = nodep->width();
                const bool rhsDependent = rhsp->user1();
                AstConst* const onep = new AstConst{fl, AstConst::WidthedValue{}, width, 1};
                AstShiftL* const shiftp = new AstShiftL{fl, onep, rhsp, width};
                shiftp->dtypeFrom(nodep);
                shiftp->user1(rhsDependent);
                AstNodeExpr* resultp = shiftp;
                if (VN_IS(nodep, PowSS) || VN_IS(nodep, PowUS)) {
                    // Signed exponent: guard 1<<n with n>=0 check
                    AstNodeExpr* const nClonep = rhsp->cloneTreePure(false);
                    nClonep->user1(rhsDependent);
                    AstConst* const zeroNp
                        = new AstConst{fl, AstConst::WidthedValue{}, rhsp->width(), 0};
                    AstGteS* const condp = new AstGteS{fl, nClonep, zeroNp};
                    condp->user1(rhsDependent);
                    AstConst* const zeroRp = new AstConst{fl, AstConst::WidthedValue{}, width, 0};
                    resultp = new AstCond{fl, condp, shiftp, zeroRp};
                    resultp->dtypeFrom(nodep);
                    resultp->user1(nodep->user1());
                }
                nodep->replaceWith(resultp);
                VL_DO_DANGLING(nodep->deleteTree(), nodep);
                iterate(resultp);
            } else {
                nodep->v3warn(CONSTRAINTIGN,
                              "Unsupported: Power (**) expression with non-2 base in constraint");
            }
        } else {
            nodep->v3warn(
                CONSTRAINTIGN,
                "Unsupported: Power (**) expression with non-constant exponent in constraint");
        }
    }
    void visit(AstPow* nodep) override { handlePow(nodep); }
    void visit(AstPowSS* nodep) override { handlePow(nodep); }
    void visit(AstPowSU* nodep) override { handlePow(nodep); }
    void visit(AstPowUS* nodep) override { handlePow(nodep); }
    // SMT-LIB2 shift operations (bvshl/bvlshr/bvashr) require both operands
    // to have the same bitvector width. Extend the narrower operand, then
    // truncate the result if the value was widened. Never truncate the shift
    // amount, as large shifts must still shift out all of the original bits.
    void handleShift(AstNodeBiop* nodep) {
        if (editFormat(nodep)) return;
        const int lhsWidth = nodep->lhsp()->width();
        const int rhsWidth = nodep->rhsp()->width();
        if (rhsWidth < lhsWidth) {
            FileLine* const fl = nodep->fileline();
            AstNodeExpr* const rhsp = nodep->rhsp()->unlinkFrBack();
            AstExtend* const extendp = new AstExtend{fl, rhsp, lhsWidth};
            // Always visit the wrapper: a rand MemberRef can have user1 unset until its
            // own visitor translates it. Copying that flag would format the entire
            // extension from the pre-randomize value. Non-rand children are still
            // formatted as constants by their own visitors.
            extendp->user1(true);
            nodep->rhsp(extendp);
        } else if (rhsWidth > lhsWidth) {
            FileLine* const fl = nodep->fileline();
            AstNodeDType* const dtypep = nodep->dtypep();
            AstNodeExpr* const lhsp = nodep->lhsp()->unlinkFrBack();
            AstNodeExpr* const extendp
                = VN_IS(nodep, ShiftRS)
                      ? static_cast<AstNodeExpr*>(new AstExtendS{fl, lhsp, rhsWidth})
                      : static_cast<AstNodeExpr*>(new AstExtend{fl, lhsp, rhsWidth});
            // Likewise, visit the extension instead of prematurely formatting rand
            // member selections as constants.
            extendp->user1(true);
            nodep->lhsp(extendp);
            nodep->dtypeSetLogicSized(rhsWidth, dtypep->numeric());
            VNRelinker relinker;
            nodep->unlinkFrBack(&relinker);
            AstSel* const selp = new AstSel{fl, nodep, 0, lhsWidth};
            selp->dtypep(dtypep);
            selp->user1(nodep->user1());
            relinker.relink(selp);
            iterate(selp);
            return;
        }
        editSMT(nodep, nodep->lhsp(), nodep->rhsp());
    }
    void visit(AstShiftL* nodep) override { handleShift(nodep); }
    void visit(AstShiftR* nodep) override { handleShift(nodep); }
    void visit(AstShiftRS* nodep) override { handleShift(nodep); }
    void visit(AstNodeBiop* nodep) override {
        if (editFormat(nodep)) return;
        editSMT(nodep, nodep->lhsp(), nodep->rhsp());
    }
    void visit(AstNodeUniop* nodep) override {
        if (editFormat(nodep)) return;
        editSMT(nodep, nodep->lhsp());
    }
    void visit(AstNodeTriop* nodep) override {
        if (editFormat(nodep)) return;
        editSMT(nodep, nodep->lhsp(), nodep->rhsp(), nodep->thsp());
    }
    void visit(AstCond* nodep) override {
        if (editFormat(nodep)) return;
        if (!nodep->condp()->user1()) {
            // Do not burden the solver if cond computable: (cond ? "then" : "else")
            iterate(nodep->thenp());
            iterate(nodep->elsep());
            UASSERT_OBJ(
                nodep->thenp()->isString() && nodep->elsep()->isString(), nodep,
                "Branches of conditional expression in constraint not converted to strings");
            nodep->dtypeSetString();
            return;
        }
        // Fall back to "(ite cond then else)"
        visit(static_cast<AstNodeTriop*>(nodep));
    }
    void visit(AstLogIf* nodep) override {
        if (editFormat(nodep)) return;
        if (!nodep->lhsp()->user1()) {
            // A condition on state is decided at setup, so the solver is not given an
            // implication not in force, which may name members of a null object
            FileLine* const fl = nodep->fileline();
            AstCond* const condp
                = new AstCond{fl, nodep->lhsp()->unlinkFrBack(), nodep->rhsp()->unlinkFrBack(),
                              new AstConst{fl, AstConst::BitTrue{}}};
            condp->user1(true);
            nodep->replaceWith(condp);
            VL_DO_DANGLING(pushDeletep(nodep), nodep);
            visit(condp);
            return;
        }
        visit(static_cast<AstNodeBiop*>(nodep));
    }
    void visit(AstReplicate* nodep) override {
        // Biop, but RHS is harmful
        if (editFormat(nodep)) return;
        editSMT(nodep, nodep->srcp());
    }
    void visit(AstSel* nodep) override {
        if (editFormat(nodep)) return;
        VNRelinker handle;
        FileLine* const fl = nodep->fileline();
        if (nodep->lsbp()->user1()) {
            // A random index, solved with the rest, selects from the shifted value as SMT
            // extract indices are constants. An index past the end then reads as zero.
            AstNodeExpr* const fromp = nodep->fromp()->unlinkFrBack();
            AstShiftR* const shiftp
                = new AstShiftR{fl, fromp, nodep->lsbp()->unlinkFrBack(), fromp->width()};
            shiftp->user1(true);
            nodep->fromp(shiftp);
            nodep->lsbp(new AstConst{fl, AstConst::WidthedValue{}, 32, 0});
        }
        AstNodeExpr* const msbp = new AstSFormatF{
            fl, "%1d", false,
            new AstAdd{fl, nodep->lsbp()->cloneTreePure(false),
                       new AstConst{fl, static_cast<uint32_t>(nodep->widthConst() - 1)}}};
        AstNodeExpr* const lsbp
            = new AstSFormatF{fl, "%1d", false, nodep->lsbp()->unlinkFrBack(&handle)};
        handle.relink(lsbp);

        editSMT(nodep, nodep->fromp(), lsbp, msbp);
    }
    // True if 'exprp' reads a variable the solver sets (not just user1, which can be over-marked
    // in sum/with expansion contexts). A std::randomize() with-clause argument carries no rand
    // qualifier of its own but is still part of the solve.
    static bool readsRandVar(const AstNodeExpr* const exprp) {
        return exprp->exists([](const AstNodeVarRef* const vrefp) {
            return vrefp->varp()->rand().isRandomizable() || vrefp->varp()->isStdRandomizeArg();
        });
    }
    // In the chain of element selects and struct members ending at 'nodep', the selects whose
    // index is random and whose element has a struct member selected, the one nearest the
    // variable last. Each element of such an array is a separate solver variable, so the solver
    // cannot index it.
    static std::vector<AstNodeSel*> randIndexesIntoStructs(AstNodeExpr* nodep) {
        std::vector<AstNodeSel*> selps;
        bool memberAbove = false;
        while (true) {
            if (AstStructSel* const memberp = VN_CAST(nodep, StructSel)) {
                memberAbove = true;
                nodep = memberp->fromp();
            } else if (AstNodeSel* const selp = VN_CAST(nodep, NodeSel)) {
                if (memberAbove && readsRandVar(selp->bitp())) selps.push_back(selp);
                nodep = selp->fromp();
            } else {
                return selps;
            }
        }
    }
    // Recompute the rand dependence of the chain from 'nodep' down to 'selp', whose index changed
    static bool refreshChainUser1(AstNodeExpr* const nodep, const AstNodeSel* const selp) {
        bool isRand;
        if (const AstStructSel* const memberp = VN_CAST(nodep, StructSel)) {
            isRand = refreshChainUser1(memberp->fromp(), selp);
        } else {
            const AstNodeSel* const elemp = VN_AS(nodep, NodeSel);
            isRand = (elemp == selp ? elemp->fromp()->user1()
                                    : refreshChainUser1(elemp->fromp(), selp))
                     || elemp->bitp()->user1();
        }
        nodep->user1(isRand);
        return isRand;
    }
    // Lower the integral end 'nodep' of a chain through a random index into an array of structs
    // to the bitwise or over the array of each element's value when the index selects it, so
    // zero when the index is out of bounds, as for a read (IEEE 1800-2023 7.4.6)
    bool lowerRandIndexIntoStruct(AstNodeExpr* const nodep) {
        if (!nodep->dtypep()->skipRefp()->isIntegralOrPacked()) return false;
        const std::vector<AstNodeSel*> selps = randIndexesIntoStructs(nodep);
        if (selps.empty()) return false;
        if (selps.size() > 1) {
            nodep->v3warn(E_UNSUPPORTED, "Unsupported: Constraint expression with more than one "
                                         "random index into arrays of structures");
        }
        AstNodeSel* const selp = selps.back();
        FileLine* const fl = nodep->fileline();
        const AstNodeDType* const arrDtp = selp->fromp()->dtypep()->skipRefp();
        const AstAssocArrayDType* const assocDtp = VN_CAST(arrDtp, AssocArrayDType);
        AstNodeDType* const idxDtp = assocDtp ? assocDtp->keyDTypep() : nodep->findIntDType();
        AstVar* const loopVarp = new AstVar{fl, VVarType::BLOCKTEMP, "__Vindex", idxDtp};
        AstForeachHeader* const headerp
            = new AstForeachHeader{fl, selp->fromp()->cloneTreePure(false), loopVarp};
        // Unpacked array select indices are zero based, the loop variable is in the declared range
        const AstUnpackArrayDType* const unpackDtp = VN_CAST(arrDtp, UnpackArrayDType);
        const int lo = unpackDtp ? unpackDtp->declRange().lo() : 0;
        const auto newElemIndexp = [&]() -> AstNodeExpr* {
            AstNodeExpr* const refp = new AstVarRef{fl, loopVarp, VAccess::READ};
            if (!lo) return refp;
            AstNodeExpr* const subp = new AstSub{
                fl, refp,
                new AstConst{fl, AstConst::WidthedValue{}, 32, static_cast<uint32_t>(lo)}};
            subp->dtypeSetInt();
            return subp;
        };
        AstNodeExpr* const indexp = selp->bitp()->unlinkFrBack();
        selp->bitp(newElemIndexp());
        refreshChainUser1(nodep, selp);
        VNRelinker handle;
        nodep->unlinkFrBack(&handle);
        AstNodeExpr* const randIndexp
            = adjustWidth(fl, indexp, idxDtp->width(), idxDtp->numeric());
        randIndexp->user1(true);
        AstEq* const eqp = new AstEq{fl, randIndexp, newElemIndexp()};
        eqp->user1(true);
        const int width = nodep->width();
        AstCond* const termp
            = new AstCond{fl, eqp, nodep, new AstConst{fl, AstConst::WidthedValue{}, width, 0}};
        termp->user1(true);
        AstVar* const textVarp = newTextVarp(nodep);
        AstStmtExpr* const appendp
            = newTermAppendp(fl, textVarp, VN_AS(iterateSubtreeReturnEdits(termp), NodeExpr));
        handle.relink(
            newTextBuildp(fl, textVarp, "", new AstForeach{fl, headerp, appendp},
                          newTextApplyp(fl, textVarp, "bvor", "#b" + std::string(width, '0'))));
        return true;
    }
    void visit(AstStructSel* nodep) override {
        if (editFormat(nodep)) return;
        if (lowerRandIndexIntoStruct(nodep)) return;
        const bool outermost = !m_deferRandModeHoist;
        AstNodeExpr* const origp = outermost ? nodep->cloneTree(false) : nullptr;
        VL_RESTORER(m_structSel);
        m_structSel = true;
        AstNodeUOrStructDType* const structp = nodep->memberp()->parentp();
        if (VN_IS(structp, StructDType)) {
            AstNodeExpr* const fromp = nodep->fromp();
            // The directly-referenced member must reach the solver even when it carries no rand
            // qualifier (the constraint refers to it)
            nodep->memberp()->markConstrainedRand(true);
            if (isRandQualifiedPath(fromp)) {
                markStructConstrainedRandRecurse(fromp->dtypep());
            } else {
                structp->markConstrainedRand(true);
            }
        }
        // Mark Random for structArray
        if (VN_IS(nodep->fromp(), ArraySel) || VN_IS(nodep->fromp(), DynArraySel)
            || VN_IS(nodep->fromp(), QueueSel)) {
            AstNodeExpr* const fromp = VN_AS(nodep->fromp(), NodeSel)->fromp();
            if (isRandQualifiedPath(fromp)) {
                markStructConstrainedRandRecurse(fromp->dtypep()->skipRefp()->subDTypep());
            } else {
                structp->markConstrainedRand(true);
            }
        }
        {
            VL_RESTORER(m_deferRandModeHoist);
            m_deferRandModeHoist = true;
            iterateChildren(nodep);
        }
        FileLine* const fl = nodep->fileline();
        AstSFormatF* newp = nullptr;
        AstSFormatF* const fromFmtp = VN_CAST(nodep->fromp(), SFormatF);
        if (!fromFmtp) {
            // rand_mode gated struct variable, the gate is hoisted below
            newp = new AstSFormatF{fl, "%s." + nodep->name(), false,
                                   nodep->fromp()->unlinkFrBack()};
        } else if (fromFmtp->name().rfind("%s.%s", 0) == 0) {
            // Array element name, possibly already extended by an outer struct member
            newp = new AstSFormatF{fl, fromFmtp->name() + "." + nodep->name(), false,
                                   fromFmtp->exprsp()->cloneTreePure(true)};
            if (newp->exprsp()->nextp()->name().rfind("#x", 0) == 0)
                newp->exprsp()->nextp()->name("%x");  //  for #x%x to %x
        } else {
            AstNodeExpr* const exprsp
                = fromFmtp->exprsp() ? fromFmtp->exprsp()->cloneTreePure(true) : nullptr;
            newp = new AstSFormatF{fl, fromFmtp->name() + "." + nodep->name(), false, exprsp};
        }
        nodep->replaceWith(newp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
        if (origp && !hoistRandModeOverSelectAndMember(newp, origp)) {
            VL_DO_DANGLING(pushDeletep(origp), origp);
        }
    }
    // Format of an array index or key in SMT names, normalized to standard bit widths
    static std::string keyHexFormat(const AstNodeDType* const keyDtp) {
        if (!keyDtp->isIntegralOrPacked()) return "%32x";  // String key
        const int width = keyDtp->width();
        if (width <= 8) return "%2x";
        if (width <= 16) return "%4x";
        return "%" + std::to_string(VL_WORDS_I(width) * 8) + "x";
    }
    void addStringNamePart(AstNodeExpr* const indexp, const std::string& fmt = "%32x") {
        if (m_nestedAccessp) {
            AstNodeExpr* const bitp = indexp->cloneTreePure(false);
            AstNodeExpr* const bitFormatp = new AstSFormatF{bitp->fileline(), fmt, false, bitp};
            AstSFormatF* const herep
                = new AstSFormatF{indexp->fileline(), "%s.%s", false, bitFormatp};
            m_nestedAccessp->addVarNamePart(herep, indexp->name());
        }
    }
    void visit(AstAssocSel* nodep) override {
        if (editFormat(nodep)) return;
        FileLine* const fl = nodep->fileline();
        VL_RESTORER(m_assocFromp);
        // Struct elements are registered member by member, as they are lowered
        if (!VN_IS(nodep->dtypep()->skipRefp(), NodeUOrStructDType)) m_assocFromp = nodep->fromp();
        // Keep a pre-edit clone for the rand_mode hoist below.
        AstNodeExpr* const origp = nodep->cloneTree(false);
        AstNodeExpr* const bitp = nodep->bitp();
        const AstNodeDType* const keyDtp = bitp->dtypep()->skipRefp();
        const bool keyIsPackedString = VN_IS(bitp, CvtPackString);
        const bool keyIsString = !keyIsPackedString && keyDtp->isString();
        const bool keyIsIntegral = keyDtp->isIntegralOrPacked();
        const bool elemMemberRef = VN_IS(nodep->backp(), MemberRef);
        AstAssocArrayDType* const assocDtp
            = VN_AS(nodep->fromp()->dtypep()->skipRefp(), AssocArrayDType);
        if (VN_IS(assocDtp->subDTypep()->skipRefp(), ClassRefDType)
            && (keyIsString || keyIsPackedString || keyIsIntegral) && !elemMemberRef) {
            VNRelinker relinker;
            nodep->unlinkFrBack(&relinker);
            AstCExpr* const handlep = new AstCExpr{fl, ""};
            handlep->add(nodep);
            handlep->add(".operator->()");
            handlep->dtypep(nodep->findUInt64DType());
            relinker.relink(getConstFormat(new AstCCast{fl, handlep, 64}));
            VL_DO_DANGLING(origp->deleteTree(), origp);
            return;
        }
        AstSFormatF* newp = nullptr;
        if (keyIsString) {
            addStringNamePart(bitp);
            VNRelinker handle;
            AstNodeExpr* const idxp = new AstSFormatF{fl, (m_structSel ? "%32x" : "#x%32x"), false,
                                                      nodep->bitp()->unlinkFrBack(&handle)};
            handle.relink(idxp);
            newp = editSMT(nodep, nodep->fromp(), idxp);
        } else if (keyIsPackedString) {
            AstCvtPackString* const stringp = VN_AS(nodep->bitp(), CvtPackString);
            const size_t stringSize = VN_AS(stringp->lhsp(), Const)->width();
            if (stringSize > 128) {
                stringp->v3warn(
                    CONSTRAINTIGN,
                    "Unsupported: Constrained randomization of associative array keys of "
                        << stringSize << "bits, limit is 128 bits");
            }
            addStringNamePart(nodep->bitp());
            VNRelinker handle;
            AstNodeExpr* const idxp = new AstSFormatF{fl, (m_structSel ? "%32x" : "#x%32x"), false,
                                                      stringp->lhsp()->unlinkFrBack(&handle)};
            handle.relink(idxp);
            newp = editSMT(nodep, nodep->fromp(), idxp);
        } else {
            if (keyIsIntegral) {
                const std::string fmt = (m_structSel ? "" : "#x") + keyHexFormat(keyDtp);
                if (m_nestedAccessp) addStringNamePart(nodep->bitp(), fmt);
                VNRelinker handle;
                AstNodeExpr* const idxp
                    = new AstSFormatF{fl, fmt, false, nodep->bitp()->unlinkFrBack(&handle)};
                handle.relink(idxp);
                newp = editSMT(nodep, nodep->fromp(), idxp);
            } else {
                nodep->bitp()->v3error(
                    "Illegal non-integral expression or subexpression in random constraint."
                    " (IEEE 1800-2023 18.3)");
                if (m_nestedAccessp) m_nestedAccessp->error();
            }
        }
        if (newp && m_structSel && newp->name() == "(select %s %s)") { newp->name("%s.%s"); }
        if (!newp || !hoistRandModeOverSelectAndMember(newp, origp)) {
            VL_DO_DANGLING(origp->deleteTree(), origp);
        }
    }
    void renameArrayExpr(AstSFormatF* const newp) const {
        if (m_structSel) {
            newp->name("%s.%s");
            // Without leading zeros, as registered, so the name does not depend on index width
            newp->exprsp()->nextp()->name("%0x");
        }
    }
    void visit(AstArraySel* nodep) override {
        if (editFormat(nodep)) return;
        FileLine* const fl = nodep->fileline();
        VNRelinker handle;
        if (lowerRandIndexIntoStruct(nodep)) return;
        const bool indexIsRand = readsRandVar(nodep->bitp());
        if (m_nestedAccessp) {
            AstNodeExpr* const bitp = nodep->bitp()->cloneTreePure(false);
            AstNodeExpr* const bitFormatp
                = indexIsRand ? new AstSFormatF{bitp->fileline(), bitp->name(), false, nullptr}
                              : new AstSFormatF{bitp->fileline(), "%0x", false, bitp};
            AstSFormatF* const herep
                = new AstSFormatF{nodep->fileline(), "%s.%s", false, bitFormatp};
            if (AstSel* const selp = VN_CAST(bitp, Sel)) {
                m_nestedAccessp->addVarNamePart(herep, selp->fromp()->name());
            } else {
                m_nestedAccessp->addVarNamePart(herep, bitp->name());
            }
            if (indexIsRand) {
                nodep->v3warn(E_UNSUPPORTED,
                              "Unsupported: Randomized index in complex expression");
                m_nestedAccessp->error();
                VL_DO_DANGLING(bitp->deleteTree(), bitp);
                return;
            }
        }
        if (indexIsRand) {
            // Index depends on rand variable -- keep as SMT symbol.
            // Array index sort is 32-bit, so zero-extend narrower indices.
            AstNodeExpr* indexp = nodep->bitp()->unlinkFrBack(&handle);
            if (indexp->width() < 32) {
                AstExtend* const extendp = new AstExtend{fl, indexp, 32};
                extendp->user1(true);
                indexp = extendp;
            }
            handle.relink(indexp);
            AstSFormatF* const newp = editSMT(nodep, nodep->fromp(), indexp);
            renameArrayExpr(newp);
        } else {
            // Index is constant or non-rand -- format as hex literal.
            // Keep a pre-edit clone for the rand_mode hoist below.
            AstNodeExpr* const origp = nodep->cloneTree(false);
            AstNodeExpr* const indexp
                = new AstSFormatF{fl, "#x%8x", false, nodep->bitp()->unlinkFrBack(&handle)};
            handle.relink(indexp);
            AstSFormatF* const newp = editSMT(nodep, nodep->fromp(), indexp);
            renameArrayExpr(newp);
            if (!newp || !hoistRandModeOverSelectAndMember(newp, origp)) {
                VL_DO_DANGLING(origp->deleteTree(), origp);
            }
        }
    }
    // True iff exprp is an element of a class's own instance mode array.
    static bool isRandModeGate(const AstNodeExpr* exprp) {
        const AstDynArraySel* const atp = VN_CAST(exprp, DynArraySel);
        if (!atp) return false;
        const AstVar* varp = nullptr;
        if (const AstVarRef* const refp = VN_CAST(atp->fromp(), VarRef)) {
            varp = refp->varp();
        } else if (const AstMemberRef* const memberRefp = VN_CAST(atp->fromp(), MemberRef)) {
            varp = memberRefp->varp();
        }
        if (!varp) return false;
        const AstClass* const classp = VN_CAST(varp->user2p(), Class);
        return classp && classp->user2p() == varp;
    }
    // Lift a rand_mode Cond above the (select ...) chain of a frozen array element.
    bool hoistRandModeOverSelectAndMember(AstSFormatF* newp, AstNodeExpr* origp) {
        if (m_deferRandModeHoist) return false;
        // Only for selects yielding a non-array element (full chains)
        if (VN_IS(origp->dtypep()->skipRefp(), UnpackArrayDType)) return false;
        // Walk nested "(select %s %s)" frames down to a mode-gating AstCond
        std::vector<AstSFormatF*> frames;
        AstCond* modeCondp = nullptr;
        for (AstSFormatF* curp = newp;
             curp
             && (curp->name() == "(select %s %s)" || curp->name() == "%s.%s"
                 || curp->name().rfind("%s.", 0) == 0);) {
            AstNodeExpr* const firstp = curp->exprsp();
            frames.push_back(curp);
            if (AstCond* const condp = VN_CAST(firstp, Cond)) {
                if (isRandModeGate(condp->condp())) modeCondp = condp;
                break;
            }
            curp = VN_CAST(firstp, SFormatF);
        }
        if (!modeCondp) return false;
        FileLine* const fl = newp->fileline();
        AstNodeExpr* const modep = modeCondp->condp()->unlinkFrBack();
        AstNodeExpr* activep = modeCondp->thenp()->unlinkFrBack();
        // Rebuild the select chain text around the SMT name, innermost first
        for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
            AstNodeExpr* const remainingArgsp = VN_CAST((*it)->exprsp()->nextp(), NodeExpr);
            if (remainingArgsp) { remainingArgsp->unlinkFrBackWithNext(); }
            activep = new AstSFormatF{fl, (*it)->name(), false,
                                      AstNode::addNext(activep, remainingArgsp)};
        }
        AstCond* const hoistp = new AstCond{fl, modep, activep, getConstFormat(origp)};
        hoistp->user1(true);  // Mark as formatted
        newp->replaceWith(hoistp);
        VL_DO_DANGLING(pushDeletep(newp), newp);
        return true;
    }
    void visit(AstMemberRef* nodep) override {
        // Check if rootVar is globalConstrained
        if (nodep->varp()->rand().isRandomizable() && nodep->fromp()) {
            FileLine* const fl = nodep->fileline();
            if (m_nestedAccessp) {
                AstSFormatF* const formatp = new AstSFormatF{fl, nodep->name(), false, nullptr};
                m_nestedAccessp->addVarNamePart(new AstSFormatF{fl, "%s.%s", false, formatp},
                                                nodep->name());
            }
            AstNode* rootNodep = nodep->fromp();
            while (const AstMemberRef* const memberRefp = VN_CAST(rootNodep, MemberRef)) {
                rootNodep = memberRefp->fromp();
            }

            AstNodeSel* arraySelp = VN_CAST(rootNodep, ArraySel);
            if (!arraySelp) arraySelp = VN_CAST(rootNodep, AssocSel);

            if (arraySelp) {
                AstNodeDType* const arrayDtp = arraySelp->fromp()->dtypep()->skipRefp();
                AstNodeDType* const elemDtp
                    = arrayDtp->subDTypep() ? arrayDtp->subDTypep()->skipRefp() : nullptr;
                if (elemDtp && VN_IS(elemDtp, ClassRefDType)) {
                    // An element of an array variable, of any dimensions, whose objects are
                    // all registered (see createSolverArrayHandle)
                    const AstNodeExpr* basep = arraySelp->fromp();
                    while (const AstNodeSel* const selp = VN_CAST(basep, NodeSel)) {
                        basep = selp->fromp();
                    }
                    const bool isSimple = nodep->fromp() == rootNodep && VN_IS(basep, VarRef);
                    if (!isSimple && !m_nestedAccessp) {
                        m_nestedAccessp = new NestedAccessPath(nodep->cloneTree(false),
                                                               &m_firstExpressionInsideIndexp);
                        AstSFormatF* const formatp
                            = new AstSFormatF{fl, nodep->name(), false, nullptr};
                        m_nestedAccessp->addVarNamePart(
                            new AstSFormatF{fl, "%s.%s", false, formatp}, nodep->name());
                    }
                    VL_RESTORER(m_structSel);
                    m_structSel = true;
                    nodep->user1(true);
                    arraySelp->user1(true);
                    AstNodeExpr* const origp = nodep->cloneTree(false);
                    iterateChildren(nodep);
                    AstSFormatF* const newp = new AstSFormatF{fl, "%s." + nodep->name(), false,
                                                              nodep->fromp()->unlinkFrBack()};
                    nodep->replaceWith(newp);
                    if (!hoistRandModeOverSelectAndMember(newp, origp))
                        VL_DO_DANGLING(origp->deleteTree(), origp);
                    VL_DO_DANGLING(pushDeletep(nodep), nodep);
                    VL_DO_DANGLING(delete m_nestedAccessp, m_nestedAccessp);
                    return;
                }
            }
            // Check if the root variable participates in global constraints
            if (const AstVarRef* const varRefp = VN_CAST(rootNodep, VarRef)) {
                AstVar* const constrainedVarp = varRefp->varp();
                if (constrainedVarp->globalConstrained() && nodep->user1()) {
                    bool const beforeIterate = m_nestedAccessp;
                    // Global constraint - unwrap the MemberRef
                    iterateChildren(nodep);
                    if (beforeIterate) {
                        nodep->replaceWith(new AstSFormatF{fl, "%s." + nodep->name(), false,
                                                           nodep->fromp()->unlinkFrBack()});
                    } else {
                        nodep->replaceWith(nodep->fromp()->unlinkFrBack());
                    }
                    VL_DO_DANGLING(nodep->deleteTree(), nodep);
                    return;
                }
            }
        }
        // Handle MemberRef references created by captureRefByThis()
        if (VN_IS(nodep->fromp(), VarRef)
            && nodep->fromp()->user1()  // Depending on a randomized variable
            && nodep->user2p()  // Pointer to containing module
            && VN_AS(nodep->user2p(), NodeModule) == nodep->varp()->user2p()) {
            // Convert to VarRef
            AstVarRef* const varRefp
                = new AstVarRef{nodep->fileline(), nodep->varp(), VAccess::READ};
            varRefp->user1(nodep->varp()->rand().isRandomizable());
            varRefp->classOrPackagep(VN_AS(nodep->user2p(), NodeModule));
            nodep->replaceWith(varRefp);
            VL_DO_DANGLING(pushDeletep(nodep), nodep);
            visit(varRefp);
        } else if (nodep->user1() && isFrontElementSel(nodep->fromp())) {
            // Class ref array element member access (e.g., items[i].val)
            const AstNodeSel* const selp = VN_AS(nodep->fromp(), NodeSel);
            AstNodeDType* const arrayDtp = selp->fromp()->dtypep()->skipRefp();
            AstNodeDType* const elemDtp = arrayDtp->subDTypep()->skipRefp();
            if (VN_IS(elemDtp, ClassRefDType)) {
                AstNodeExpr* const origp = nodep->cloneTree(false);
                VL_RESTORER(m_structSel);
                m_structSel = true;
                {
                    VL_RESTORER(m_deferRandModeHoist);
                    m_deferRandModeHoist = true;
                    iterateChildren(nodep);
                }
                FileLine* const fl = nodep->fileline();
                AstSFormatF* newp = nullptr;
                if (AstSFormatF* const fromp = VN_CAST(nodep->fromp(), SFormatF)) {
                    if (fromp->name() == "%s.%s") {
                        newp = new AstSFormatF{fl, "%s.%s." + nodep->name(), false,
                                               fromp->exprsp()->cloneTreePure(true)};
                    } else {
                        newp = new AstSFormatF{fl, fromp->name() + "." + nodep->name(), false,
                                               nullptr};
                    }
                } else {
                    newp = new AstSFormatF{fl, nodep->name(), false, nullptr};
                }
                nodep->replaceWith(newp);
                VL_DO_DANGLING(pushDeletep(nodep), nodep);
                if (!hoistRandModeOverSelectAndMember(newp, origp)) {
                    VL_DO_DANGLING(pushDeletep(origp), origp);
                }
                return;
            }
            // Not a class ref element, fall through to normal handling
            iterateChildren(nodep);
            nodep->replaceWith(nodep->fromp()->unlinkFrBack());
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        } else if (nodep->user1()) {
            iterateChildren(nodep);
            nodep->replaceWith(nodep->fromp()->unlinkFrBack());
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        } else {
            editFormat(nodep);
        }
    }
    void visit(AstSFormatF* nodep) override {}
    void visit(AstConstraintIf* nodep) override {
        // Outside a fold, this if's branches are folded here and m_constraintVars collects
        // their names for the constraint replacing it; a nested if adds to its parent's fold
        const bool foldOwner = !m_wantSingle;
        UASSERT_OBJ(!foldOwner || m_constraintVars.empty(), nodep,
                    "Constraint names of an earlier fold were not taken over");
        AstNodeExpr* newp = nullptr;
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* const thenp = editSingle(fl, nodep->thensp());
        AstNodeExpr* const elsep = editSingle(fl, nodep->elsesp());
        if (thenp && elsep) {
            newp = new AstCond{fl, nodep->condp()->unlinkFrBack(), thenp, elsep};
        } else if (thenp) {
            newp = new AstLogIf{fl, nodep->condp()->unlinkFrBack(), thenp};
        } else if (elsep) {
            AstNodeExpr* const condp = nodep->condp()->unlinkFrBack();
            AstNodeExpr* const notp = new AstLogNot{fl, condp};
            notp->user1(condp->user1());  // Solver-dependent exactly when the condition is.
            newp = new AstLogIf{fl, notp, elsep};
        }
        if (newp) {
            newp->dtypeSetBit();  // Result is boolean (prevents bare-var != 0 wrapping)
            newp->user1(true);  // Assume result-dependent
            AstConstraintExpr* const exprp = new AstConstraintExpr{fl, newp};
            nodep->replaceWith(exprp);
            // Iterated next (AstNode::iterateAndNext), and takes over the folded names
            if (foldOwner) m_foldTakerp = exprp;
        } else {
            nodep->unlinkFrBack();
        }
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
    }
    void visit(AstGenBlock* nodep) override {
        // Dubious but this is what we used to do. Does that mean no randomzie
        // methods work under a generage block?
    }
    void visit(AstConstraintForeach* nodep) override {
        // Convert to plain foreach
        FileLine* const fl = nodep->fileline();

        if (!nodep->bodyp()) {
            nodep->unlinkFrBack();
        } else if (m_wantSingle) {
            if (AstNodeExpr* const itemp = editSingle(fl, nodep->bodyp())) {
                AstVar* const textVarp = newTextVarp(nodep);
                AstNodeStmt* const bodyp
                    = prependDistPreamble(nodep, newTermAppendp(fl, textVarp, itemp));
                nodep->replaceWith(newTextBuildp(
                    fl, textVarp, "", new AstForeach{fl, nodep->headerp()->unlinkFrBack(), bodyp},
                    newTextApplyp(fl, textVarp, "bvand", "#b1")));
            } else {
                nodep->unlinkFrBack();  // The body folded to nothing, e.g. only empty sets.
            }
        } else {
            VL_RESTORER(m_foreachBodyp);
            VL_RESTORER_COPY(m_foreachIdxVars);
            for (AstNode* const elemp : nodep->headerp()->elementspList()) {
                if (const AstVar* const varp = VN_CAST(elemp, Var)) m_foreachIdxVars.insert(varp);
            }
            AstBegin* const holderp
                = SmtUtil::newItemsHolderp(fl, nodep->bodyp()->unlinkFrBackWithNext());
            m_foreachBodyp = holderp;
            AstNodeStmt* const bodyp = prependDistPreamble(nodep, holderp);
            nodep->replaceWith(
                new AstBegin{fl, m_uniqueNames.get("__VrandBlock"),
                             new AstForeach{fl, nodep->headerp()->unlinkFrBack(), bodyp}, true});
            iterateAndNextNull(holderp->declsp());
            SmtUtil::replaceWithLowered(holderp);
        }
        UASSERT_OBJ(!nodep->user3p(), nodep, "Dist bucket preamble not injected into foreach");
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
    }
    void visit(AstConstraintBefore* nodep) override {
        // Generate solveBefore() calls for each (lhs, rhs) variable pair.
        // Do NOT iterate children -- these are variable references, not constraint expressions.
        FileLine* const fl = nodep->fileline();
        AstNodeModule* const genModp = VN_AS(m_genp->user2p(), NodeModule);

        for (AstNodeExpr* const lhsp : nodep->lhsspList()) {
            if (const AstCMethodHard* const methodp = VN_CAST(lhsp, CMethodHard)) {
                if (methodp->method() == VCMethod::ASSOC_SIZE) continue;
            }
            AstNodeExpr* const lhsTestp = buildSolveBeforeNameExpr(fl, lhsp);
            if (!lhsTestp) {
                lhsp->v3fatalSrc("Unexpected expression type in solve...before lhs");
                continue;
            }
            VL_DO_DANGLING(lhsTestp->deleteTree(), lhsTestp);
            for (AstNodeExpr* const rhsp : nodep->rhsspList()) {
                if (const AstCMethodHard* const methodp = VN_CAST(rhsp, CMethodHard)) {
                    if (methodp->method() == VCMethod::ASSOC_SIZE) continue;
                }
                AstNodeExpr* const rhsNamep = buildSolveBeforeNameExpr(fl, rhsp);
                if (!rhsNamep) {
                    rhsp->v3fatalSrc("Unexpected expression type in solve...before rhs");
                    continue;
                }
                AstCMethodHard* const callp = new AstCMethodHard{
                    fl, new AstVarRef{fl, genModp, m_genp, VAccess::READWRITE},
                    VCMethod::RANDOMIZER_SOLVE_BEFORE};
                callp->dtypeSetVoid();
                callp->addPinsp(buildSolveBeforeNameExpr(fl, lhsp));
                callp->addPinsp(rhsNamep);
                nodep->addHereThisAsNext(callp->makeStmt());
            }
        }
        VL_DO_DANGLING(nodep->unlinkFrBack()->deleteTree(), nodep);
    }
    void visit(AstConstraintUnique* nodep) override {
        FileLine* const fl = nodep->fileline();

        AstBegin* initp;
        AstVar* genVarp;
        AstNodeModule* genModp = nullptr;
        if (m_inlineInitBlockp) {
            // A randomize() with {} inline block's own per-invocation
            // function/generator, as every other write_var call site in this
            // visitor already uses. Registering there instead of unconditionally
            // into the class's constructor/persistent generator lets the
            // registration re-run on every call, seeing the array's current
            // (possibly just-resolved-this-call) size, rather than freezing it at
            // construction time. Its generator is a function-local var referenced
            // directly, with no module qualifier (genModp stays null).
            initp = m_inlineInitBlockp;
            genVarp = m_genp;
        } else {
            initp = newInitBlockp(VN_AS(m_memberMap.findMember(m_classp, "new"), NodeFTask));
            genVarp = SmtUtil::getRandomGenerator(m_classp);
            UASSERT_OBJ(genVarp, nodep, "No generator variable");
            genModp = VN_AS(genVarp->user2p(), NodeModule);
            UASSERT_OBJ(genModp, nodep, "genVarp has no NodeModule set");
        }
        // Every remaining ConstraintExprVisitor construction site passes a non-null
        // genp whenever m_classp is set (class-level: only reached inside
        // `if (genp) {...}` in visit(AstClass*); with{}-block: always a freshly
        // created local generator var), so genVarp can no longer be null here.
        UASSERT_OBJ(genVarp, nodep, "No generator variable");
        const auto genVarRefp = [&](VAccess access) -> AstVarRef* {
            return genModp ? new AstVarRef{fl, genModp, genVarp, access}
                           : new AstVarRef{fl, genVarp, access};
        };

        // Registration calls emitted where the unique statement stood, so they end up
        // in the constraint setup task and re-run on every randomize()
        AstNode* setupStmtsp = nullptr;
        // Under a condition the distinctness must instead become part of the guarded
        // constraint expression, which needs an element count known at verilation time
        std::vector<std::string> smtExprs;
        for (AstNodeExpr* const itemp : nodep->rangespList()) {
            if (AstVarRef* const varRefp = VN_CAST(itemp, VarRef)) {
                AstVar* const varp = varRefp->varp();
                AstNodeModule* const varModp = VN_AS(varp->user2p(), NodeModule);
                UASSERT_OBJ(varModp, nodep, "varp has no NodeModule set");
                AstNodeDType* const dtypep = varp->dtypep()->skipRefp();

                const static auto dynDTypeSupported
                    = [](const AstNodeDType* const dtypep) -> bool {
                    return VN_IS(dtypep, DynArrayDType) || VN_IS(dtypep, QueueDType)
                           || VN_IS(dtypep, AssocArrayDType);
                };

                // Establish it is an array before asking for its element type
                uint64_t elemWidth;
                uint32_t staticSize = 0;  // Element count, zero when only known at run time
                if (const AstUnpackArrayDType* const up = VN_CAST(dtypep, UnpackArrayDType)) {
                    const AstRange* const rangep = up->rangep();
                    UASSERT_OBJ(rangep && VN_IS(rangep->leftp(), Const)
                                    && VN_IS(rangep->rightp(), Const),
                                nodep, "Unpack array does not have a constant range");
                    staticSize = up->elementsConst();
                    if (staticSize > 100) {
                        nodep->v3warn(
                            CONSTRAINTIGN,
                            "Unsupported: Unique constraint on static arrays of size > 100");
                        continue;
                    }
                    elemWidth = static_cast<uint64_t>(varp->dtypep()->width());
                } else if (dynDTypeSupported(dtypep)) {
                    elemWidth = static_cast<uint64_t>(dtypep->subDTypep()->width());
                } else {
                    nodep->v3warn(CONSTRAINTIGN, "Unsupported: Unique constraint on "
                                                     << dtypep->prettyDTypeName(false));
                    continue;
                }

                // Ensure it is ONLY 1-D by checking that the element type is not an array/queue
                const AstNodeDType* const subp = dtypep->subDTypep()->skipRefp();
                if (VN_IS(subp, NodeArrayDType) || VN_IS(subp, QueueDType)
                    || VN_IS(subp, DynArrayDType) || VN_IS(subp, AssocArrayDType)
                    || VN_IS(subp, WildcardArrayDType)) {
                    nodep->v3warn(CONSTRAINTIGN,
                                  "Unsupported: Unique constraint on multidimensional arrays");
                    continue;
                }

                if (m_wantSingle && !staticSize) {
                    nodep->v3warn(CONSTRAINTIGN,
                                  "Unsupported: Unique constraint on dynamically sized array "
                                  "inside conditional constraint");
                    continue;
                }

                // A with{}-block's own registration must use the per-instance
                // m_inlineWrittenVars (fresh for each ConstraintExprVisitor pass), not
                // the permanent, compile-time-once AstVar::user3() -- otherwise a
                // unique{} target that isn't itself size-constrained (so the two-phase
                // solve's manual refresh loop doesn't cover it) never gets write_var'd
                // again on the second pass, once the class generator copy in between
                // has dropped its first-pass registration. This mirrors the general
                // (non-unique) write_var dedup a few hundred lines up, which already
                // makes exactly this distinction.
                const bool alreadyWritten = m_inlineInitBlockp
                                                ? m_inlineWrittenVars.count(varp->name()) > 0
                                                : varp->user3();
                if (!alreadyWritten) {
                    varp->user3(true);  // Solver owns it; __VBasicRand must not overwrite
                    if (m_inlineInitBlockp) m_inlineWrittenVars.insert(varp->name());
                    // Convert to C string
                    AstNodeExpr* const varnamep = new AstCExpr{
                        fl, AstCExpr::Pure{}, "\"" + varp->name() + "\"", varp->width()};

                    AstCMethodHard* const writeVarCallp = new AstCMethodHard{
                        fl, genVarRefp(VAccess::READ), VCMethod::RANDOMIZER_WRITE_VAR};
                    AstVarRef* const argVarRefp = new AstVarRef{fl, varp, VAccess::READ};
                    if (m_classp) argVarRefp->classOrPackagep(varModp);
                    writeVarCallp->addPinsp(argVarRefp);
                    writeVarCallp->addPinsp(new AstConst{fl, AstConst::Unsized64{}, elemWidth});
                    writeVarCallp->addPinsp(varnamep);
                    writeVarCallp->addPinsp(new AstConst{fl, 1});  // Dimension
                    const RandomizeMode randMode = {.asUQuad = varp->user1()};
                    if (randMode.usesMode) {
                        writeVarCallp->addPinsp(
                            new AstConst{fl, AstConst::Unsized64{}, randMode.index});
                    }
                    writeVarCallp->dtypeSetVoid();
                    initp->addStmtsp(SmtUtil::makeRegistrationStmts(writeVarCallp));
                }

                // A solver-sized container is resized between solve passes; joining the
                // size-constrained set gets its element table refreshed in between
                if (varp->user4p() && m_sizeConstrainedArraysp) {
                    m_sizeConstrainedArraysp->insert(varp);
                }

                if (m_wantSingle) {
                    // Fewer than two elements are trivially distinct
                    if (staticSize < 2) continue;
                    // Named in the text below, so the folded constraint must record it too.
                    // Visited from the if's fold, outside any constraint expression, so
                    // m_constraintVarsp is not set: add to the fold's names directly
                    m_constraintVars.insert(varp->name());
                    std::string exprStr = "(__Vbv (distinct";
                    for (uint32_t i = 0; i < staticSize; ++i) {
                        exprStr += " (select " + varp->name() + " #x";
                        for (int shift = 28; shift >= 0; shift -= 4) {
                            exprStr += "0123456789abcdef"[(i >> shift) & 0xf];
                        }
                        exprStr += ')';
                    }
                    smtExprs.emplace_back(exprStr + "))");
                    continue;
                }

                AstNodeExpr* const namep = new AstConst{fl, AstConst::String{}, varp->name()};
                AstCMethodHard* const randUniqueCallp = new AstCMethodHard{
                    fl, genVarRefp(VAccess::READ), VCMethod::RANDOMIZER_UNIQUE, namep};
                randUniqueCallp->dtypep(nodep->findVoidDType());
                randUniqueCallp->addPinsp(new AstConst{fl, *m_uniqueConstraintIdp});
                setupStmtsp = AstNode::addNext(setupStmtsp, new AstStmtExpr{fl, randUniqueCallp});
            }
        }
        ++(*m_uniqueConstraintIdp);
        if (m_wantSingle && !smtExprs.empty()) {
            std::string exprStr = smtExprs.front();
            if (smtExprs.size() > 1) {
                exprStr = "(bvand";
                for (const std::string& oneExprp : smtExprs) exprStr += " " + oneExprp;
                exprStr += ')';
            }
            AstSFormatF* const newp = new AstSFormatF{fl, exprStr, false, nullptr};
            nodep->replaceWith(newp);
            VL_DO_DANGLING(pushDeletep(nodep), nodep);
            return;
        }
        if (setupStmtsp) nodep->addHereThisAsNext(setupStmtsp);
        nodep->unlinkFrBack();
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
    }

    void visit(AstConstraintExpr* nodep) override {
        // IEEE 1800-2023 18.5.13: 'disable soft' is a meta-level directive on
        // the constraint graph, lowered to a void RANDOMIZER_DISABLE_SOFT
        // call.  Conditional occurrences (if / foreach / implication body)
        // are rewritten by extractConditionalDisableSofts() before this
        // visitor runs, so anything we see here is unconditional.
        VL_RESTORER(m_firstExpressionInsideIndexp);
        // Outside a fold this constraint is emitted here with only its own names: those it
        // records, plus the folded names when it replaces an if (see visit(AstConstraintIf*))
        std::set<std::string> vars;
        if (!m_wantSingle) {
            if (nodep == m_foldTakerp) {
                vars.swap(m_constraintVars);
                m_foldTakerp = nullptr;
            }
            UASSERT_OBJ(m_constraintVars.empty(), nodep,
                        "Constraint names carried over from another constraint");
        }
        VL_RESTORER(m_constraintVarsp);
        m_constraintVarsp = m_wantSingle ? &m_constraintVars : &vars;
        if (nodep->isDisableSoft()) {
            nodep->replaceWith(buildDisableSoftCallStmt(nodep));
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        }
        makeBoolean(nodep);
        if (AstNodeExpr* const condp = newCurrentSizeCondp(nodep->exprp())) {
            AstLogIf* const ifp
                = new AstLogIf{condp->fileline(), condp, nodep->exprp()->unlinkFrBack()};
            ifp->user1(true);
            nodep->exprp(ifp);
        }
        iterateChildren(nodep);
        if (m_wantSingle) {
            nodep->replaceWith(nodep->exprp()->unlinkFrBack());
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        }
        // Emit as soft or hard constraint per IEEE 1800-2023 18.5.13
        const VCMethod method = nodep->isDistPick() ? VCMethod::RANDOMIZER_SOFT_DIST
                                : nodep->isSoft()   ? VCMethod::RANDOMIZER_SOFT
                                                    : VCMethod::RANDOMIZER_HARD;
        AstCMethodHard* const callp = new AstCMethodHard{
            nodep->fileline(),
            new AstVarRef{nodep->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                          VAccess::READWRITE},
            method, nodep->exprp()->unlinkFrBack()};
        callp->dtypeSetVoid();
        if (method == VCMethod::RANDOMIZER_HARD) {
            // hard() pin layout is asserted in EmitCFunc: the variable list is always pin 2
            callp->addPinsp(
                new AstCExpr{nodep->fileline(), AstCExpr::Pure{}, constraintVarsList(vars)});
        }
        // Pass filename, lineno, and source as separate arguments
        // This allows EmitC to call protect() on filename, similar to VL_STOP
        // Add filename parameter
        callp->addPinsp(new AstCExpr{nodep->fileline(), AstCExpr::Pure{},
                                     "\"" + nodep->fileline()->filename() + "\""});
        // Add line number parameter
        const uint32_t lineno = static_cast<uint32_t>(nodep->fileline()->lineno());
        callp->addPinsp(new AstConst{nodep->fileline(), lineno});
        // Add source text parameter (empty if --protect-ids to avoid source leakage)
        std::string prettyText;
        if (!v3Global.opt.protectIds()) {
            prettyText = nodep->fileline()->prettySource();
            size_t pos = 0;
            while ((pos = prettyText.find('"', pos)) != std::string::npos) {
                prettyText.insert(pos, "\\");
                pos += std::strlen("\\\"");
            }
        }
        callp->addPinsp(
            new AstCExpr{nodep->fileline(), AstCExpr::Pure{}, "\"" + prettyText + "\""});
        nodep->replaceWith(callp->makeStmt());
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
    }
    void visit(AstDynArraySel* nodep) override { visitElementSel(nodep); }
    void visit(AstQueueSel* nodep) override {
        if (!nodep->fromBack()) {
            visitElementSel(nodep);
            return;
        }
        if (nodep->user1()) {
            nodep->v3warn(CONSTRAINTIGN,
                          "Unsupported: randomizing this expression, treating as state");
            nodep->user1(false);
        }
        editFormat(nodep);
    }
    void visit(AstCMethodHard* nodep) override {
        if (editFormat(nodep)) return;
        FileLine* const fl = nodep->fileline();

        if (nodep->method() == VCMethod::ARRAY_INSIDE) {
            const bool randArr = nodep->fromp()->user1();

            const AstNodeDType* const arrDtp = nodep->fromp()->dtypep()->skipRefp();
            AstNodeDType* idxDtp;
            if (const AstAssocArrayDType* const adtp = VN_CAST(arrDtp, AssocArrayDType)) {
                idxDtp = adtp->keyDTypep();
            } else if (VN_IS(arrDtp, WildcardArrayDType)) {
                idxDtp = nodep->findStringDType();
            } else {
                idxDtp = nodep->findIntDType();
            }
            AstVar* const newVarp = new AstVar{fl, VVarType::BLOCKTEMP, "__Vinside", idxDtp};
            AstNodeExpr* const idxRefp = new AstVarRef{nodep->fileline(), newVarp, VAccess::READ};
            AstForeachHeader* const headerp
                = new AstForeachHeader{fl, nodep->fromp()->cloneTreePure(false), newVarp};
            AstNodeExpr* const selp
                = newSel(nodep->fileline(), nodep->fromp()->unlinkFrBack(), idxRefp);
            selp->user1(randArr);
            AstNode* const itemp = new AstEq{fl, selp, nodep->pinsp()->unlinkFrBack()};
            itemp->user1(true);

            AstVar* const textVarp = newTextVarp(nodep);
            AstStmtExpr* const appendp
                = newTermAppendp(fl, textVarp, VN_AS(iterateSubtreeReturnEdits(itemp), NodeExpr));
            nodep->replaceWith(newTextBuildp(fl, textVarp, "",
                                             new AstForeach{fl, headerp, appendp},
                                             newTextApplyp(fl, textVarp, "bvor", "#b0")));
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        }

        // Array reduction methods (sum, product, and, or, xor)
        if (isReduction(nodep)) {

            AstWith* const withp = nodep->withp();

            // For 'with' clause: check array size limit and item.index support
            if (withp) {
                if (AstUnpackArrayDType* const adtypep
                    = VN_CAST(nodep->fromp()->dtypep()->skipRefp(), UnpackArrayDType)) {
                    const int arraySize = adtypep->elementsConst();
                    if (arraySize > v3Global.opt.constraintArrayLimit()) {
                        nodep->v3warn(CONSTRAINTIGN,
                                      "Constraint array reduction ignored (array size "
                                          + cvtToStr(arraySize)
                                          + " exceeds --constraint-array-limit of "
                                          + cvtToStr(v3Global.opt.constraintArrayLimit())
                                          + "), treating as state");
                        nodep->user1(false);
                        if (editFormat(nodep)) return;
                        nodep->v3fatalSrc("Method not handled in constraints? " << nodep);
                        return;
                    }
                }
            }

            // For without 'with' clause: need random array for variable registration
            const bool hasRandomArray = nodep->fromp()->user1();
            if (!withp && !hasRandomArray) {
                // No 'with' clause and not a random array - can't handle
                nodep->v3warn(CONSTRAINTIGN,
                              "Unsupported: randomizing this expression, treating as state");
                nodep->user1(false);
                if (editFormat(nodep)) return;
                nodep->v3fatalSrc("Method not handled in constraints? " << nodep);
                return;
            }

            // Create loop variable and header
            AstVar* const loopVarp
                = new AstVar{fl, VVarType::BLOCKTEMP, "__Vreduce", nodep->findIntDType()};
            AstForeachHeader* const headerp
                = new AstForeachHeader{fl, nodep->fromp()->cloneTreePure(false), loopVarp};

            // SMT operation and its identity element, of the result width
            const int width = nodep->dtypep()->width();
            const char* smtOp = nullptr;
            std::string identity;
            if (nodep->method() == VCMethod::ARRAY_R_SUM) {
                smtOp = "bvadd";
                identity = "#b" + std::string(width, '0');
            } else if (nodep->method() == VCMethod::ARRAY_R_PRODUCT) {
                smtOp = "bvmul";
                identity = (width > 0) ? "#b" + std::string(width - 1, '0') + "1" : "#b0";
            } else if (nodep->method() == VCMethod::ARRAY_R_AND) {
                smtOp = "bvand";
                identity = "#b" + std::string(width, '1');
            } else if (nodep->method() == VCMethod::ARRAY_R_OR) {
                smtOp = "bvor";
                identity = "#b" + std::string(width, '0');
            } else {  // ARRAY_R_XOR
                smtOp = "bvxor";
                identity = "#b" + std::string(width, '0');
            }

            AstVar* const textVarp = newTextVarp(nodep);
            // The element selects register the array with the solver, as for other constraints
            AstNodeExpr* const elemSelp = newSel(fl, nodep->fromp()->unlinkFrBack(),
                                                 new AstVarRef{fl, loopVarp, VAccess::READ});
            elemSelp->user1(hasRandomArray);
            AstNodeStmt* bodyp;
            if (withp) {
                // With 'with' clause: evaluate expression for each element
                const VSigning resultSigning = nodep->dtypep()->numeric();
                AstNode* perElemExprp = withp->exprp()->cloneTreePure(false);
                if (AstLambdaArgRef* const rootRefp = VN_CAST(perElemExprp, LambdaArgRef)) {
                    if (rootRefp->index()) {
                        // item.index at root -> replace with loop variable, adjust width
                        AstVarRef* const loopRefp = new AstVarRef{fl, loopVarp, VAccess::READ};
                        perElemExprp = adjustWidth(fl, loopRefp, width, resultSigning);
                    } else {
                        // item at root -> replace with array element
                        perElemExprp = elemSelp->cloneTreePure(false);
                    }
                    VL_DO_DANGLING(rootRefp->deleteTree(), rootRefp);
                } else {
                    perElemExprp->foreach([&](AstLambdaArgRef* refp) {
                        if (refp->index()) {
                            // item.index -> replace with loop variable, adjust width
                            AstVarRef* const loopRefp = new AstVarRef{fl, loopVarp, VAccess::READ};
                            AstNode* const replacementp
                                = adjustWidth(fl, loopRefp, width, resultSigning);
                            refp->replaceWith(replacementp);
                        } else {
                            // item -> replace with array element
                            refp->replaceWith(elemSelp->cloneTreePure(false));
                        }
                        VL_DO_DANGLING(pushDeletep(refp), refp);
                    });
                }
                VL_DO_DANGLING(elemSelp->deleteTree(), elemSelp);

                // enum-literal folding pass already ran -- re-fold the literals.
                perElemExprp = V3Const::constifyEdit(perElemExprp);

                perElemExprp->foreach([&](AstNode* nodep) {
                    // Don't mark loop variable references as randomizable
                    if (!VN_IS(nodep, Const)) {
                        if (AstNodeVarRef* const vrefp = VN_CAST(nodep, NodeVarRef)) {
                            if (vrefp->varp() != loopVarp) nodep->user1(true);
                        } else {
                            nodep->user1(true);
                        }
                    }
                });

                // Apply the operator to the text so far and the element's term
                AstNodeExpr* const openp = new AstConcatN{
                    fl, new AstConst{fl, AstConst::String{}, "(" + std::string{smtOp} + " "},
                    new AstVarRef{fl, textVarp, VAccess::READ}};
                bodyp = new AstAssign{
                    fl, new AstVarRef{fl, textVarp, VAccess::WRITE},
                    new AstConcatN{fl, openp, new AstConst{fl, AstConst::String{}, " "}}};
                bodyp->addNext(newTextAppendp(
                    fl, textVarp, VN_AS(iterateSubtreeReturnEdits(perElemExprp), NodeExpr)));
                bodyp->addNext(
                    newTextAppendp(fl, textVarp, new AstConst{fl, AstConst::String{}, ")"}));
            } else {
                // Without 'with' clause: each element is a term
                bodyp = newTermAppendp(fl, textVarp,
                                       VN_AS(iterateSubtreeReturnEdits(elemSelp), NodeExpr));
            }

            // Build final expression
            AstForeach* const foreachp = new AstForeach{fl, headerp, bodyp};
            if (withp) {
                // For 'with' clause: the nested operator terms, built from the identity
                nodep->replaceWith(newTextBuildp(fl, textVarp, identity, foreachp,
                                                 new AstVarRef{fl, textVarp, VAccess::READ}));
            } else {
                // For without 'with' clause: the operator applied to the element terms
                nodep->replaceWith(newTextBuildp(fl, textVarp, "", foreachp,
                                                 newTextApplyp(fl, textVarp, smtOp, identity)));
            }
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
            return;
        }

        // We've handled DYN_SIZE already if they should be randomized
        if (nodep->method() == VCMethod::DYN_SIZE || nodep->method() == VCMethod::ASSOC_SIZE) {
            AstNodeExpr* nodeExprp = nodep->fromp();
            // Check if it is a pure chain of MemberRef ended with VarRef
            // if not throw warning
            while (VN_IS(nodeExprp, MemberRef)) {
                nodeExprp = VN_AS(nodeExprp, MemberRef)->fromp();
            }
            if (VN_IS(nodeExprp, VarRef)) {
                nodep->replaceWith(getConstFormat(nodep->cloneTreePure(false)));
                VL_DO_DANGLING(nodep->deleteTree(), nodep);
                return;
            }
        }

        nodep->v3warn(CONSTRAINTIGN,
                      "Unsupported: randomizing this expression, treating as state");
        nodep->user1(false);

        if (editFormat(nodep)) return;
        nodep->v3fatalSrc("Method not handled in constraints? " << nodep);
    }
    void visit(AstNodeFTaskRef* nodep) override {
        if (editFormat(nodep)) return;

        AstFunc* const funcp = VN_CAST(nodep->taskp(), Func);
        if (!funcp) {
            // Tasks have no return value and can't appear in expressions.
            // Parser rejects this, so reaching here indicates a compiler bug.
            nodep->v3fatalSrc("Unexpected task call in constraint expression");
            return;
        }

        AstNodeExpr* const retExprp = extractReturnExpr(funcp);
        if (!retExprp) {
            nodep->v3warn(CONSTRAINTIGN,
                          "Unsupported: complex function in constraint, treating as state");
            nodep->user1(false);
            if (editFormat(nodep)) return;
            return;
        }

        // Map formal parameters to actual arguments using V3Task infrastructure
        const V3TaskConnects tconnects
            = V3Task::taskConnects(nodep, funcp->declsp(), nullptr, false);

        // Clone return expression, substitute params with args.
        // Track the root via a local pointer: when the root itself is a VarRef to a port
        // (e.g. body `F = d;`), the cloned root has no back pointer, so foreach's
        // replaceWith would trip the "no back" assertion -- substitute the root pointer
        // directly instead.
        AstNodeExpr* inlinedp = retExprp->cloneTreePure(false);
        for (const auto& tconnect : tconnects) {
            const AstVar* const portp = tconnect.first;
            AstArg* const argp = tconnect.second;
            if (!argp || !argp->exprp()) continue;
            if (AstVarRef* const rootRefp = VN_CAST(inlinedp, VarRef)) {
                if (rootRefp->varp() == portp) {
                    inlinedp = argp->exprp()->cloneTreePure(false);
                    VL_DO_DANGLING(rootRefp->deleteTree(), rootRefp);
                    continue;
                }
            }
            inlinedp->foreach([&](AstVarRef* refp) {
                if (refp->varp() == portp) {
                    refp->replaceWith(argp->exprp()->cloneTreePure(false));
                    VL_DO_DANGLING(refp->deleteTree(), refp);
                }
            });
        }

        inlinedp->dtypep(nodep->dtypep());
        propagateUser1InlineRecurse(inlinedp);
        nodep->replaceWith(inlinedp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
        iterate(inlinedp);
    }
    // Statements among the items need no lowering: the hoisted conditional disable-softs, the
    // registrations of a foreach body, and those that earlier items were lowered to
    void visit(AstNodeStmt* nodep) override {}
    void visit(AstNodeExpr* nodep) override {
        if (editFormat(nodep)) return;
        nodep->v3fatalSrc(
            "Visit function missing? Constraint function missing for math node: " << nodep);
    }
    void visit(AstNode* nodep) override {
        nodep->v3fatalSrc(
            "Visit function missing? Constraint function missing for node: " << nodep);
    }

    // Build the runtime statement that calls RANDOMIZER_DISABLE_SOFT on the
    // variable referenced by the given AstConstraintExpr.  Parser enforces
    // constraint_primary operand (verilog.y, IEEE 1800-2023 18.5.13).
    AstNodeStmt* buildDisableSoftCallStmt(AstConstraintExpr* nodep) {
        std::string varName;
        if (const AstNodeVarRef* const vrefp = VN_CAST(nodep->exprp(), NodeVarRef)) {
            varName = vrefp->name();
        } else if (const AstMemberRef* const memberRefp = VN_CAST(nodep->exprp(), MemberRef)) {
            varName = memberRefp->name();
        } else {
            nodep->v3fatalSrc("Unexpected expression type in disable soft");
        }
        AstCMethodHard* const callp = new AstCMethodHard{
            nodep->fileline(),
            new AstVarRef{nodep->fileline(), VN_AS(m_genp->user2p(), NodeModule), m_genp,
                          VAccess::READWRITE},
            VCMethod::RANDOMIZER_DISABLE_SOFT,
            new AstConst{nodep->fileline(), AstConst::String{}, varName}};
        callp->dtypeSetVoid();
        return callp->makeStmt();
    }

    // Pre-pass: for every AstConstraintExpr(isDisableSoft) nested inside an
    // AstConstraintIf subtree (any depth), return a list of runtime AstIf
    // statements `if (accumulated_cond) randomizer.disable_soft(var);` where
    // accumulated_cond AND-folds the enclosing then/else branch conditions.
    // The original ConstraintExpr is replaced with `1'b1` so editSingle()
    // folds the surrounding boolean cleanly.  Caller appends the returned
    // list to the constraint-items chain; that chain becomes the setup task
    // body, which runs before the solver on every randomize() call -- giving
    // disable-soft real conditional semantics per IEEE 1800-2023 18.5.13.
    AstNode* extractConditionalDisableSofts(AstNode* itemsp, AstNodeExpr* outerCondp) {
        AstNode* hoistListp = nullptr;
        for (AstNode* const stmtp : VNList<AstNode>{itemsp}) {
            if (AstConstraintIf* const ifp = VN_CAST(stmtp, ConstraintIf)) {
                FileLine* const fl = ifp->fileline();
                // then branch: accumulated = outer && this.cond
                AstNodeExpr* const thenCondp
                    = outerCondp ? static_cast<AstNodeExpr*>(
                                       new AstLogAnd{fl, outerCondp->cloneTreePure(false),
                                                     ifp->condp()->cloneTreePure(false)})
                                 : ifp->condp()->cloneTreePure(false);
                if (AstNode* const thenHoistp
                    = extractConditionalDisableSofts(ifp->thensp(), thenCondp)) {
                    hoistListp
                        = hoistListp ? AstNode::addNext(hoistListp, thenHoistp) : thenHoistp;
                }
                VL_DO_DANGLING(thenCondp->deleteTree(), thenCondp);
                if (ifp->elsesp()) {
                    // else branch: accumulated = outer && !this.cond
                    AstNodeExpr* const notInnerp
                        = new AstLogNot{fl, ifp->condp()->cloneTreePure(false)};
                    AstNodeExpr* const elseCondp
                        = outerCondp ? static_cast<AstNodeExpr*>(new AstLogAnd{
                                           fl, outerCondp->cloneTreePure(false), notInnerp})
                                     : notInnerp;
                    if (AstNode* const elseHoistp
                        = extractConditionalDisableSofts(ifp->elsesp(), elseCondp)) {
                        hoistListp
                            = hoistListp ? AstNode::addNext(hoistListp, elseHoistp) : elseHoistp;
                    }
                    VL_DO_DANGLING(elseCondp->deleteTree(), elseCondp);
                }
            } else if (AstConstraintExpr* const exprp = VN_CAST(stmtp, ConstraintExpr)) {
                if (exprp->isDisableSoft() && outerCondp) {
                    FileLine* const fl = exprp->fileline();
                    AstIf* const hoistIfp = new AstIf{fl, outerCondp->cloneTreePure(false),
                                                      buildDisableSoftCallStmt(exprp), nullptr};
                    hoistListp = hoistListp ? AstNode::addNext(hoistListp,
                                                               static_cast<AstNode*>(hoistIfp))
                                            : static_cast<AstNode*>(hoistIfp);
                    // Replace in-tree disable-soft with a no-op boolean
                    // constraint so editSingle() folds cleanly.
                    AstConstraintExpr* const truep
                        = new AstConstraintExpr{fl, new AstConst{fl, AstConst::BitTrue{}}};
                    exprp->replaceWith(truep);
                    VL_DO_DANGLING(exprp->deleteTree(), exprp);
                }
            }
            // foreach/unique bodies are left untouched: disable-soft inside
            // a foreach would need per-iteration condition support, and
            // unique cannot legally contain disable-soft.
        }
        return hoistListp;
    }

    // IEEE 1800-2023 18.5.1: A bare expression used as a constraint is
    // implicitly treated as "expr != 0" when wider than 1 bit.
    // Must wrap before iterateChildren, which converts to SMT format.
    static void makeBoolean(AstConstraintExpr* nodep) {
        AstNodeExpr* const exprp = nodep->exprp();
        if (exprp->width() <= 1) return;
        FileLine* const fl = exprp->fileline();
        const V3Number numZero{fl, exprp->width(), 0};
        AstNodeExpr* const neqp = new AstNeq{fl, exprp->unlinkFrBack(), new AstConst{fl, numZero}};
        neqp->user1(true);  // Mark as rand-dependent for SMT path
        nodep->exprp(neqp);
    }
    // Copy of guardp && condp, guardp nullptr if none
    static AstNodeExpr* newGuardp(AstNodeExpr* guardp, AstNodeExpr* condp) {
        if (!guardp) return condp;
        AstNodeExpr* const andp
            = new AstLogAnd{condp->fileline(), guardp->cloneTreePure(false), condp};
        andp->user1(guardp->user1() || condp->user1());
        return andp;
    }
    // Unlink the soft constraints under itemp, returning them each guarded by guardp and the
    // conditions of the ifs they are under below itemp
    static AstNodeConstraintItem* takeSofts(AstNode* itemp, AstNodeExpr* guardp) {
        FileLine* const fl = itemp->fileline();
        AstNodeConstraintItem* softsp = nullptr;
        const auto takeAll = [&](AstNode* itemsp, AstNodeExpr* itemsGuardp) {
            for (AstNode* const subp : VNList<AstNode>{itemsp}) {
                softsp = AstNode::addNext(softsp, takeSofts(subp, itemsGuardp));
            }
            VL_DO_DANGLING(itemsGuardp->deleteTree(), itemsGuardp);
        };
        if (AstConstraintExpr* const exprp = VN_CAST(itemp, ConstraintExpr)) {
            if (!exprp->isSoft()) return nullptr;
            makeBoolean(exprp);
            AstLogIf* const ifp
                = new AstLogIf{fl, guardp->cloneTreePure(false), exprp->exprp()->unlinkFrBack()};
            ifp->user1(true);
            exprp->exprp(ifp);
            softsp = exprp->unlinkFrBack();
        } else if (AstConstraintIf* const ifp = VN_CAST(itemp, ConstraintIf)) {
            takeAll(ifp->thensp(), newGuardp(guardp, ifp->condp()->cloneTreePure(false)));
            AstNodeExpr* const notp = new AstLogNot{fl, ifp->condp()->cloneTreePure(false)};
            notp->user1(ifp->condp()->user1());
            takeAll(ifp->elsesp(), newGuardp(guardp, notp));
        } else if (AstConstraintForeach* const foreachp = VN_CAST(itemp, ConstraintForeach)) {
            takeAll(foreachp->bodyp(), guardp->cloneTreePure(false));
            if (softsp) {
                // A copy stays with the rest, and this foreach takes the soft constraints, with
                // the dist bucket preamble their chains read
                AstConstraintForeach* const hardp = foreachp->cloneTree(false);
                hardp->user3p(nullptr);
                foreachp->replaceWith(hardp);
                if (AstNode* const hardsp = foreachp->bodyp()) {
                    VL_DO_DANGLING(hardsp->unlinkFrBackWithNext()->deleteTree(), hardsp);
                }
                foreachp->addBodyp(softsp);
                softsp = foreachp;
            }
        }
        return softsp;
    }
    // Move the soft constraints under each if after it, guarded by its conditions, as an if is
    // folded to one hard constraint (see visit(AstConstraintIf*))
    static void hoistSofts(AstNode* itemsp) {
        for (AstNode* const itemp : VNList<AstNode>{itemsp}) {
            if (AstConstraintForeach* const foreachp = VN_CAST(itemp, ConstraintForeach)) {
                hoistSofts(foreachp->bodyp());
            } else if (VN_IS(itemp, ConstraintIf)) {
                if (AstNode* const softsp = takeSofts(itemp, nullptr)) itemp->addNextHere(softsp);
            }
        }
    }

public:
    // CONSTRUCTORS
    explicit ConstraintExprVisitor(AstClass* classp, VMemberMap& memberMap, AstNode* nodep,
                                   AstBegin* inlineInitp, AstVar* genp, AstVar* randModeVarp,
                                   std::set<std::string>& writtenVars,
                                   uint32_t* uniqueConstraintIdp, V3UniqueNames& uniqueNames,
                                   VInsertionSet<AstVar*>* sizeConstrainedArraysp = nullptr,
                                   AstNodeFTask* prepareConstrainedArraysp = nullptr,
                                   const SmtUtil::HandleSizeRefs* handleSizeRefsp = nullptr)
        : m_classp{classp}
        , m_inlineInitBlockp{inlineInitp}
        , m_genp{genp}
        , m_randModeVarp{randModeVarp}
        , m_memberMap{memberMap}
        , m_writtenVars{writtenVars}
        , m_sizeConstrainedArraysp{sizeConstrainedArraysp}
        , m_prepareConstrainedArraysp{prepareConstrainedArraysp}
        , m_handleSizeRefsp{handleSizeRefsp}
        , m_uniqueConstraintIdp{uniqueConstraintIdp}
        , m_uniqueNames{uniqueNames} {
        if (!inlineInitp) {
            for (AstNode* abovep = nodep; abovep && !m_constraintTaskp;
                 abovep = abovep->aboveLoopp()) {
                m_constraintTaskp = VN_CAST(abovep, NodeFTask);
            }
        }
        // Pre-pass before SMT lowering: extract conditional disable-soft
        // directives as runtime AstIf statements and append them to the
        // constraint-items chain so they reach the setup task body.  The SMT
        // visitor skips these via visit(AstNodeStmt) above.
        if (AstNode* const hoistListp
            = nodep ? extractConditionalDisableSofts(nodep, nullptr) : nullptr) {
            nodep->addNext(hoistListp);
        }
        hoistSofts(nodep);
        iterateAndNextNull(nodep);
    }
};

//######################################################################
// SMT-LIB solver back-end

class SolverSmtLowering final : public V3SolverLowering {
    // STATE
    int m_distNum = 0;  // Dist bucket variable counter within a class for var naming
    std::set<std::string> m_writtenVars;  // Track write_var calls per class to avoid duplicates
    std::map<AstClass*, VInsertionSet<AstVar*>> m_sizeConstrainedArrays;  // Per-class arrays
    // An array whose elements' sizes constraints name
    struct InnerSized final {
        AstVar* m_arrp;  // The array
        AstVar* m_sizesp;  // Its elements' sizes, solved after its own size
        AstVar* m_resizedp;  // Whether its elements have the solved sizes, read instead then
        AstVar* m_namedp;  // Whether the setup named each element's size, so resizes it
    };
    std::map<AstClass*, std::vector<InnerSized>> m_innerSizedArrays;  // Per class constraining
    std::unordered_map<const AstVar*, InnerSized> m_innerSizeVars;  // Per array
    // Size variables each constraint keeps in range
    std::set<std::pair<const AstConstraint*, const AstVar*>> m_rangedSizes;
    // Per class, the arrays its constraints name the size variables of, so resized only where
    // the setup of such a constraint runs
    std::map<AstClass*, VInsertionSet<AstVar*>> m_namedSizeArrays;
    using HandleSizeRefs = SmtUtil::HandleSizeRefs;
    std::map<AstClass*, HandleSizeRefs> m_handleSizeRefs;  // Per class constraining
    std::unordered_set<const AstClass*> m_sizePhaseClasses;  // Solving sizes before elements
    uint32_t m_uniqueConstraintId = 0;  // current ID of unique call

    // METHODS
    // Reference to the rand object handle a constraint was cloned from, named by the path of
    // handles before its own name (V3Randomize), or nullptr for a class's own constraint
    AstNodeExpr* newClonedFromPathp(AstClass* classp, const AstConstraint* constrp) {
        FileLine* const fl = constrp->fileline();
        const std::string& name = constrp->name();
        const size_t sepLen = std::strlen(GLOBAL_CONSTRAINT_SEPARATOR);
        AstNodeExpr* pathp = nullptr;
        for (size_t start = 0, pos;
             (pos = name.find(GLOBAL_CONSTRAINT_SEPARATOR, start)) != std::string::npos;
             start = pos + sepLen) {
            const std::string memberName = name.substr(start, pos - start);
            AstClass* ownerp = classp;
            AstVar* varp;  // The handle may be declared in a base class
            while (!(varp = VN_CAST(m_memberMap.findMember(ownerp, memberName), Var))) {
                ownerp = ownerp->extendsp()->classp();
            }
            const AstClassRefDType* const refp
                = VN_CAST(varp->dtypep()->skipRefp(), ClassRefDType);
            // An array's elements are checked in the foreach their constraint was cloned into
            if (!refp) break;
            pathp = pathp ? static_cast<AstNodeExpr*>(new AstMemberRef{fl, pathp, varp})
                          : new AstVarRef{fl, ownerp, varp, VAccess::READ};
            classp = refp->classp();
        }
        return pathp;
    }
    AstVar* getStaticRandModeVar(AstClass* const classp) {
        return m_modeVars.staticRandModeVarp(classp);
    }
    AstVar* getStaticConstraintModeVar(AstClass* const classp) {
        return m_modeVars.staticConstraintModeVarp(classp);
    }
    static AstVar* getConstraintModeVar(AstClass* const classp) {
        return RandModeVars::constraintModeVarp(classp);
    }

    // Expand unique{a,b,c} with explicit elements into pairwise != constraints.
    // Whole-array unique{arr} is left for ConstraintExprVisitor's rand_unique handling.
    // Recurses into conditional and foreach bodies, so that the pairwise
    // constraints stay under the guard they were written under.
    static void expandUniqueElementList(AstNode* itemsp) {
        for (AstNode* const itemp : VNList<AstNode>{itemsp}) {
            if (const AstConstraintIf* const ifp = VN_CAST(itemp, ConstraintIf)) {
                expandUniqueElementList(ifp->thensp());
                expandUniqueElementList(ifp->elsesp());
                continue;
            }
            if (const AstConstraintForeach* const foreachp = VN_CAST(itemp, ConstraintForeach)) {
                expandUniqueElementList(foreachp->bodyp());
                continue;
            }
            AstConstraintUnique* const uniquep = VN_CAST(itemp, ConstraintUnique);
            if (!uniquep) continue;

            std::vector<AstNodeExpr*> exprItems;
            bool hasArrayVarRef = false;
            for (AstNodeExpr* const rp : uniquep->rangespList()) {
                if (const AstVarRef* const vrp = VN_CAST(rp, VarRef)) {
                    // A container's elements are made distinct by rand_unique, not pairwise
                    const AstNodeDType* const dtypep = vrp->varp()->dtypep()->skipRefp();
                    if (VN_IS(dtypep, NodeArrayDType) || VN_IS(dtypep, QueueDType)
                        || VN_IS(dtypep, DynArrayDType) || VN_IS(dtypep, AssocArrayDType)
                        || VN_IS(dtypep, WildcardArrayDType)) {
                        hasArrayVarRef = true;
                        continue;
                    }
                }
                exprItems.push_back(rp);
            }

            if (exprItems.size() >= 2) {
                FileLine* const fl = uniquep->fileline();
                for (size_t i = 0; i < exprItems.size(); i++) {
                    for (size_t j = i + 1; j < exprItems.size(); j++) {
                        AstNodeExpr* const lhsp = exprItems[i]->cloneTree(false);
                        AstNodeExpr* const rhsp = exprItems[j]->cloneTree(false);
                        AstNeq* const neqp = new AstNeq{fl, lhsp, rhsp};
                        neqp->user1(true);
                        AstConstraintExpr* const cexprp = new AstConstraintExpr{fl, neqp};
                        uniquep->addNextHere(cexprp);
                    }
                }
                if (!hasArrayVarRef) {
                    uniquep->unlinkFrBack();
                    VL_DO_DANGLING(uniquep->deleteTree(), uniquep);
                }
            } else if (exprItems.size() == 1 && !hasArrayVarRef) {
                // A set of one element is unique whatever that element holds
                uniquep->unlinkFrBack();
                VL_DO_DANGLING(uniquep->deleteTree(), uniquep);
            }
        }
    }
    void createRandomGenerator(AstClass* const classp) {
        if (classp->user3p()) return;
        if (classp->extendsp()) {
            createRandomGenerator(classp->extendsp()->classp());
            return;
        }
        AstVar* const genp = new AstVar{classp->fileline(), VVarType::MEMBER, "constraint",
                                        classp->findBasicDType(VBasicDTypeKwd::RANDOM_GENERATOR)};
        genp->user2p(classp);
        classp->addMembersp(genp);
        classp->user3p(genp);
    }
    AstTask* createPrepareConstrainedArraysTask(AstClass* const classp) {
        static const char* const name = "__Vprepare_constrained_arrays";
        AstTask* const taskp = new AstTask{classp->fileline(), name};
        taskp->classMethod(true);
        classp->addMembersp(taskp);
        m_memberMap.insert(classp, taskp);
        return taskp;
    }
    AstTask* getCreateAggrResizeTask(AstClass* const classp) {
        static constexpr const char* const name = "__Vresize_constrained_arrays";
        AstTask* resizeTaskp = VN_AS(m_memberMap.findMember(classp, name), Task);
        if (resizeTaskp) return resizeTaskp;
        resizeTaskp = new AstTask{classp->fileline(), name};
        resizeTaskp->classMethod(true);
        resizeTaskp->isVirtual(true);
        classp->addMembersp(resizeTaskp);
        m_memberMap.insert(classp, resizeTaskp);
        return resizeTaskp;
    }
    static void addSetRandMode(AstNodeFTask* const ftaskp, AstVar* const genp,
                               AstVar* const randModeVarp) {
        FileLine* const fl = ftaskp->fileline();
        AstCMethodHard* const setRandModep = new AstCMethodHard{
            fl, new AstVarRef{fl, VN_AS(genp->user2p(), NodeModule), genp, VAccess::WRITE},
            VCMethod::CLASS_SET_RANDMODE,
            new AstVarRef{fl, VN_AS(randModeVarp->user2p(), NodeModule), randModeVarp,
                          VAccess::READ}};
        setRandModep->dtypeSetVoid();
        ftaskp->addStmtsp(setRandModep->makeStmt());
    }
    static void addSetStaticRandMode(AstNodeFTask* const ftaskp, AstVar* const genp,
                                     AstVar* const staticRandModeVarp) {
        FileLine* const fl = ftaskp->fileline();
        AstCMethodHard* const setp = new AstCMethodHard{
            fl, new AstVarRef{fl, VN_AS(genp->user2p(), NodeModule), genp, VAccess::WRITE},
            VCMethod::RANDOMIZER_SET_STATIC_RANDMODE,
            new AstVarRef{fl, VN_AS(staticRandModeVarp->user2p(), NodeModule), staticRandModeVarp,
                          VAccess::READ}};
        setp->dtypeSetVoid();
        ftaskp->addStmtsp(setp->makeStmt());
    }
    AstNodeStmt* wrapIfConstraintMode(AstClass* classp, AstConstraint* const constrp,
                                      AstNodeStmt* stmtp) {
        const RandomizeMode rmode = {.asUQuad = constrp->user1()};
        AstVar* const modeVarp = constrp->isStatic() ? getStaticConstraintModeVar(classp)
                                                     : getConstraintModeVar(classp);
        return RandModeVars::wrapIfMode(rmode, modeVarp, stmtp);
    }
    // Task adding the constraints of constrp, of class classp, to the solver
    static AstTask* getCreateSetupTaskp(AstClass* const classp, AstConstraint* const constrp) {
        if (AstTask* const taskp = VN_AS(constrp->user2p(), Task)) return taskp;
        AstTask* const taskp
            = new AstTask{classp->fileline(), constrp->name() + "_setup_constraint"};
        taskp->classMethod(true);
        classp->addMembersp(taskp);
        constrp->user2p(taskp);
        return taskp;
    }
    // The bit the setup of a constraint naming the size variable of array arrVarp sets, so the
    // variable is solved, and is otherwise pinned to the array's size (IEEE 1800-2023 18.4)
    AstVar* getCreateSizeNamedVarp(AstVar* const arrVarp) {
        AstClass* const classp = VN_AS(arrVarp->user2p(), Class);
        const std::string name = "__V" + arrVarp->name() + "_size_named";
        if (AstVar* const varp = VN_CAST(m_memberMap.findMember(classp, name), Var)) return varp;
        return newMemberVarp(classp, name, arrVarp->findBitDType());
    }
    // That bit of the object holding the array arrRefp, a VarRef or a MemberRef through handles,
    // references
    AstNodeExpr* newSizeNamedRefp(AstNodeExpr* const arrRefp) {
        const AstMemberRef* const memberRefp = VN_CAST(arrRefp, MemberRef);
        AstVar* const arrVarp = memberRefp ? memberRefp->varp() : VN_AS(arrRefp, VarRef)->varp();
        return buildMemberRefExprp(arrRefp, getCreateSizeNamedVarp(arrVarp));
    }
    // Set it, where no handle on the way is null
    AstNodeStmt* newSetSizeNamedp(AstNodeExpr* const arrRefp, const bool named) {
        FileLine* const fl = arrRefp->fileline();
        AstNodeStmt* const setp = new AstAssign{fl, newSizeNamedRefp(arrRefp),
                                                new AstConst{fl, AstConst::BitTrue{}, named}};
        AstNodeExpr* const notNullp = SmtUtil::newHandlesNotNullp(arrRefp);
        return notNullp ? new AstIf{fl, notNullp, setp} : setp;
    }
    // After the setups of classp's constraints, pin the size variable of each array they name the
    // size of, also through handles, to the array's size where no setup named it, and clear the
    // bits the setups set
    void addUnnamedSizePins(AstClass* const classp, AstTask* const setupAllTaskp,
                            AstVar* const genp) {
        FileLine* const fl = classp->fileline();
        // Pin the size variable sizeName of the array arrRefp references
        const auto addPin = [&](AstNodeExpr* const arrRefp, const std::string& sizeName) {
            AstNodeStmt* const clearp = newSetSizeNamedp(arrRefp, false);
            AstNodeExpr* const unnamedp = new AstLogNot{fl, newSizeNamedRefp(arrRefp)};
            AstNodeExpr* const notNullp = SmtUtil::newHandlesNotNullp(arrRefp);
            AstCMethodHard* const sizep = new AstCMethodHard{fl, arrRefp, VCMethod::DYN_SIZE};
            sizep->dtypeSetInt();
            AstNodeStmt* pinp = new AstIf{fl, unnamedp, newPinp(fl, genp, sizeName, sizep)};
            if (notNullp) pinp = new AstIf{fl, notNullp, pinp};
            setupAllTaskp->addStmtsp(pinp);
            setupAllTaskp->addStmtsp(clearp);
        };
        VInsertionSet<AstVar*> arrays;
        for (AstClass* cp = classp; cp; cp = cp->extendsp() ? cp->extendsp()->classp() : nullptr) {
            const auto it = m_namedSizeArrays.find(cp);
            if (it != m_namedSizeArrays.end()) arrays.insert(it->second.begin(), it->second.end());
        }
        for (AstVar* const arrVarp : arrays) {
            addPin(newMemberRefp(fl, arrVarp, VAccess::READ),
                   VN_AS(arrVarp->user4p(), Var)->name());
        }
        for (const auto& nameRef : collectHandleSizeRefs(classp)) {
            addPin(nameRef.second->cloneTree(false), nameRef.first);
        }
    }
    // Task resizing the arrays constrp sizes
    static AstTask* getCreateResizerTaskp(AstClass* const classp, AstConstraint* const constrp) {
        if (AstTask* const taskp = VN_AS(constrp->user3p(), Task)) return taskp;
        AstTask* const taskp
            = new AstTask{classp->fileline(), constrp->name() + "_resize_constrained_array"};
        taskp->classMethod(true);
        classp->addMembersp(taskp);
        constrp->user3p(taskp);
        return taskp;
    }
    AstNodeStmt* implementConstraintsClear(FileLine* const fileline, AstVar* const genp) {
        AstCMethodHard* const clearp = new AstCMethodHard{
            fileline,
            new AstVarRef{fileline, VN_AS(genp->user2p(), NodeModule), genp, VAccess::READWRITE},
            VCMethod::RANDOMIZER_CLEARCONSTRAINTS};
        clearp->dtypeSetVoid();
        return clearp->makeStmt();
    }
    AstNodeStmt* implementConstraintsClearAll(FileLine* const fileline, AstVar* const genp) {
        AstCMethodHard* const clearp = new AstCMethodHard{
            fileline,
            new AstVarRef{fileline, VN_AS(genp->user2p(), NodeModule), genp, VAccess::READWRITE},
            VCMethod::RANDOMIZER_CLEARALL};
        clearp->dtypeSetVoid();
        return clearp->makeStmt();
    }
    // Get or create a size variable for a constrained dynamic/queue/assoc array.
    // Returns the size variable. Sets wasCreated=true if a new variable was made.
    AstVar* createOrGetSizeVar(AstClass* const classp, AstVar* const arrVarp, FileLine* const fl,
                               AstNodeDType* const signed32DTypep, bool& wasCreated) {
        AstVar* sizeVarp = VN_CAST(arrVarp->user4p(), Var);
        wasCreated = false;
        if (!sizeVarp) {
            sizeVarp
                = new AstVar{fl, VVarType::MEMBER, SmtUtil::sizeVarName(arrVarp), signed32DTypep};
            classp->addMembersp(sizeVarp);
            m_memberMap.insert(classp, sizeVarp);
            sizeVarp->user2p(classp);
            arrVarp->user4p(sizeVarp);
            wasCreated = true;
        }
        return sizeVarp;
    }
    // Build the constraint keeping the solved size sizep of an array of type dtypep to the sizes
    // the array can have: non-negative, as sizes are solved as signed ints, and for a bounded
    // queue at most its bound + 1 (IEEE 1800-2023 7.10.5). sizep has user1 set for solver
    // visibility, as the expressions built here have.
    static AstConstraintExpr* newSizeRangep(FileLine* const fl, AstNodeExpr* const sizep,
                                            const AstNodeDType* const dtypep) {
        AstNodeExpr* rangep = new AstGteS{fl, sizep, new AstConst{fl, 0}};
        rangep->user1(true);
        const AstQueueDType* const queueDtp = VN_CAST(dtypep->skipRefp(), QueueDType);
        if (queueDtp && queueDtp->boundp()) {
            AstNodeExpr* const maxp
                = new AstLteS{fl, sizep->cloneTree(false),
                              new AstConst{fl, static_cast<uint32_t>(queueDtp->boundConst() + 1)}};
            maxp->user1(true);
            rangep = new AstLogAnd{fl, rangep, maxp};
            rangep->user1(true);
        }
        return new AstConstraintExpr{fl, rangep};
    }
    // The newSizeRangep constraint of the size variable of array arrVarp
    AstConstraintExpr* createSizeRangeConstraint(FileLine* const fl, AstVar* const sizeVarp,
                                                 const AstVar* const arrVarp,
                                                 AstNodeExpr* derefFromp = nullptr) {
        AstNodeExpr* const refp = derefFromp ? buildMemberRefExprp(derefFromp, sizeVarp)
                                             : new AstVarRef{fl, sizeVarp, VAccess::READ};
        refp->user1(true);
        return newSizeRangep(fl, refp, arrVarp->dtypep());
    }
    // Returns MemberRef chain, with deepest VarRef being reference to deepestVarp
    AstNodeExpr* buildMemberRefExprp(AstNodeExpr* exprp, AstVar* deepestVarp) {
        UASSERT_OBJ(VN_IS(exprp, MemberRef) || VN_IS(exprp, VarRef), exprp,
                    "Should be MemberRef or VarRef");

        AstNodeExpr* resExprp = nullptr;
        if (const AstMemberRef* const memberRefp = VN_CAST(exprp, MemberRef)) {
            resExprp = buildMemberRefExprp(memberRefp->fromp(), nullptr);
            AstVar* varp = memberRefp->varp();
            if (deepestVarp) varp = deepestVarp;
            resExprp = new AstMemberRef{exprp->fileline(), resExprp, varp};
        } else if (const AstVarRef* const varRefp = VN_CAST(exprp, VarRef)) {
            AstVar* varp = varRefp->varp();
            if (deepestVarp) varp = deepestVarp;
            resExprp = new AstVarRef{exprp->fileline(), VN_AS(varp->user2p(), NodeModule), varp,
                                     VAccess::READWRITE};
        }

        resExprp->user1(true);
        return resExprp;
    }
    // Replace sizep, the '.size()' of a dynamic array or queue reached through object handles,
    // as 's.arr.size()', with the array's size variable, setting rangep to the constraint
    // keeping the variable to the array's sizes. The first time sizeRefs meets the array,
    // records the variable there and returns the statement resizing the array to it.
    AstNodeStmt* lowerHandleSizep(AstCMethodHard* const sizep, HandleSizeRefs& sizeRefs,
                                  AstConstraintExpr*& rangep) {
        FileLine* const fl = sizep->fileline();
        AstMemberRef* const arrRefp = VN_AS(sizep->fromp(), MemberRef);
        AstVar* const arrVarp = arrRefp->varp();
        bool wasCreated = false;
        AstVar* const sizeVarp = createOrGetSizeVar(VN_AS(arrVarp->user2p(), Class), arrVarp, fl,
                                                    sizep->findIntDType(), wasCreated);
        AstMemberRef* const sizeRefp = VN_AS(buildMemberRefExprp(arrRefp, sizeVarp), MemberRef);
        AstMemberRef*& templatep = sizeRefs[SmtUtil::buildMemberPath(sizeRefp)];
        rangep = createSizeRangeConstraint(fl, sizeVarp, arrVarp, arrRefp);
        AstNodeStmt* resizep = nullptr;
        if (!templatep) {
            templatep = arrRefp->cloneTree(false);
            pushDeletep(templatep);
            AstCMethodHard* const callp
                = new AstCMethodHard{fl, buildMemberRefExprp(arrRefp, arrVarp),
                                     VCMethod::DYN_RESIZE, buildMemberRefExprp(arrRefp, sizeVarp)};
            callp->dtypeSetVoid();
            // A constraint of a rand object is set up only where its handle is not null
            resizep = new AstIf{fl, SmtUtil::newHandlesNotNullp(arrRefp), callp->makeStmt()};
        }
        sizep->replaceWith(sizeRefp);
        VL_DO_DANGLING(sizep->deleteTree(), sizep);
        return resizep;
    }
    // Arrays reached through handles that the constraints of classp and its base classes size
    HandleSizeRefs collectHandleSizeRefs(AstClass* classp) const {
        HandleSizeRefs refs;
        for (; classp; classp = classp->extendsp() ? classp->extendsp()->classp() : nullptr) {
            const auto it = m_handleSizeRefs.find(classp);
            if (it != m_handleSizeRefs.end()) refs.insert(it->second.begin(), it->second.end());
        }
        return refs;
    }

    static void addUpdateRandVarsStmts(AstFunc* const updatep, AstNode* const stmtsp) {
        for (AstNode* const stmtp : VNList<AstNode>{stmtsp}) {
            if (AstBegin* const blockp = VN_CAST(stmtp, Begin)) {
                addUpdateRandVarsStmts(updatep, blockp->stmtsp());
                continue;
            }
            AstStmtExpr* const stmtExprp = VN_CAST(stmtp, StmtExpr);
            if (!stmtExprp) continue;
            AstCMethodHard* const methodp = VN_CAST(stmtExprp->exprp(), CMethodHard);
            if (!methodp || methodp->method() != VCMethod::RANDOMIZER_WRITE_VAR) continue;

            AstNodeVarRef* const varRefp = VN_AS(methodp->pinsp(), NodeVarRef);
            if (varRefp->varp()->lifetime().isStatic()) {
                // There is no need to update pointer to a static variable
                continue;
            }
            AstCMethodHard* const updateMethodp = new AstCMethodHard{
                methodp->fileline(), methodp->fromp()->cloneTreePure(false),
                VCMethod::RANDOMIZER_UPDATE_VAR, varRefp->cloneTreePure(false)};
            updateMethodp->dtypeSetVoid();
            AstNodeExpr* const namep = VN_AS(varRefp->nextp()->nextp(), NodeExpr);
            updateMethodp->addPinsp(namep->cloneTreePure(false));
            updateMethodp->method(VCMethod::RANDOMIZER_UPDATE_VAR);
            updatep->addStmtsp(updateMethodp->makeStmt());
        }
    }

    void addUpdateRandVarsBody(AstClass* const nodep, AstFunc* const randomizep) {
        UASSERT_OBJ(!nodep->hasRandVarsUpdate(), nodep, "__VupdateRandVars already exists");
        AstFunc* const updatep = new AstFunc{nodep->fileline(), "__VupdateRandVars"};
        updatep->classMethod(true);
        updatep->isVirtual(true);
        updatep->keepAlive(true);
        updatep->needsSyms(false);
        nodep->addMembersp(updatep);
        nodep->hasRandVarsUpdate(true);

        for (AstClass* classp = nodep; classp;
             classp = classp->extendsp() ? classp->extendsp()->classp() : nullptr) {
            AstNodeFTask* const newp = VN_AS(m_memberMap.findMember(classp, "new"), NodeFTask);
            addUpdateRandVarsStmts(updatep, newp->stmtsp());
        }
    }

    // Rewrite a LogIf-of-Dist chain into nested AstConstraintIf. The outermost
    // AstLogIf shell is left for the caller's AstConstraintExpr to free; inner
    // shells are deleted here once their children are transplanted.
    AstConstraintIf* liftLogIfChainToConstraintIf(AstLogIf* logIfp) {
        FileLine* const fl = logIfp->fileline();
        AstNodeExpr* const condp = logIfp->lhsp()->unlinkFrBack();
        AstNodeExpr* const rhsp = logIfp->rhsp()->unlinkFrBack();
        AstNodeConstraintItem* thenBodyp;
        if (AstLogIf* const innerLogIfp = VN_CAST(rhsp, LogIf)) {
            thenBodyp = liftLogIfChainToConstraintIf(innerLogIfp);
            VL_DO_DANGLING(pushDeletep(innerLogIfp), innerLogIfp);
        } else {
            thenBodyp = new AstConstraintExpr{fl, rhsp};
        }
        return new AstConstraintIf{fl, condp, thenBodyp, nullptr};
    }

    // A variable the solver draws: rand, or a std::randomize() argument
    static bool isDrawnVar(const AstVar* varp) {
        return varp->rand().isRandomizable() || varp->isStdRandomizeArg();
    }

    static bool distBoundRefsRandVar(const AstNode* boundp) {
        return boundp->exists([](const AstVarRef* vrefp) { return isDrawnVar(vrefp->varp()); });
    }

    static bool distBoundRefsModeVar(const AstNode* boundp) {
        return boundp->exists([](const AstVarRef* vrefp) {
            if (!vrefp->varp()->rand().isRandomizable()) return false;
            const RandomizeMode rmode = {.asUQuad = vrefp->varp()->user1()};
            return rmode.usesMode;
        });
    }

    // (distExpr >= lo) && (distExpr <= hi); signed comparisons for signed vars
    static AstNodeExpr* newDistRangeMembership(AstDist* distp, const AstInsideRange* irp) {
        FileLine* const fl = distp->fileline();
        const bool isSigned = distp->exprp()->isSigned();
        AstNodeExpr* const distExprGtep = newDistExprp(distp);
        AstNodeExpr* const distExprLtep = newDistExprp(distp);
        AstNodeExpr* const gep
            = isSigned ? static_cast<AstNodeExpr*>(
                             new AstGteS{fl, distExprGtep, irp->lhsp()->cloneTreePure(false)})
                       : static_cast<AstNodeExpr*>(
                             new AstGte{fl, distExprGtep, irp->lhsp()->cloneTreePure(false)});
        AstNodeExpr* const lep
            = isSigned ? static_cast<AstNodeExpr*>(
                             new AstLteS{fl, distExprLtep, irp->rhsp()->cloneTreePure(false)})
                       : static_cast<AstNodeExpr*>(
                             new AstLte{fl, distExprLtep, irp->rhsp()->cloneTreePure(false)});
        gep->user1(true);
        lep->user1(true);
        AstNodeExpr* const andp = new AstLogAnd{fl, gep, lep};
        andp->user1(true);
        return andp;
    }

    struct DistBucket final {
        AstNodeExpr* rangep;  // A single value or an InsideRange
        AstNodeExpr* weightExprp;  // Effective 64-bit weight (range weight scaled by size)
    };

    // Non-zero-weight buckets with each weight extended to 64 bits.
    std::vector<DistBucket> collectDistBuckets(AstDist* const distp) {
        FileLine* const fl = distp->fileline();
        std::vector<DistBucket> buckets;
        for (AstDistItem* const ditemp : distp->itemspList()) {
            if (const AstConst* const constp = VN_CAST(ditemp->weightp(), Const)) {
                if (constp->toUQuad() == 0) continue;
            }
            AstNodeExpr* weightExprp
                = new AstExtend{fl, ditemp->weightp()->cloneTreePure(false), 64};
            // := on a range weights every element, so scale by the range size.
            if (!ditemp->isWhole()) {
                if (const AstInsideRange* const irp = VN_CAST(ditemp->rangep(), InsideRange)) {
                    const AstConst* const lop = VN_CAST(irp->lhsp(), Const);
                    const AstConst* const hip = VN_CAST(irp->rhsp(), Const);
                    AstNodeExpr* rangeSizep;
                    if (lop && hip) {
                        const uint64_t rangeSize = hip->toUQuad() - lop->toUQuad() + 1;
                        rangeSizep = new AstConst{fl, AstConst::Unsized64{}, rangeSize};
                    } else {
                        rangeSizep = new AstAdd{
                            fl, new AstConst{fl, AstConst::Unsized64{}, 1},
                            new AstSub{fl,
                                       new AstExtend{fl, irp->rhsp()->cloneTreePure(false), 64},
                                       new AstExtend{fl, irp->lhsp()->cloneTreePure(false), 64}}};
                    }
                    weightExprp = new AstMul{fl, weightExprp, rangeSizep};
                }
            }
            buckets.push_back({ditemp->rangep(), weightExprp});
        }
        return buckets;
    }

    // Membership test for one bucket: a range comparison or an equality.
    static AstNodeExpr* newDistMembershipTerm(AstDist* distp, AstNodeExpr* rangep) {
        if (const AstInsideRange* const irp = VN_CAST(rangep, InsideRange)) {
            return newDistRangeMembership(distp, irp);
        }
        FileLine* const fl = distp->fileline();
        AstNodeExpr* const eqExprp = newDistExprp(distp);
        AstNodeExpr* const eqp = new AstEq{fl, eqExprp, rangep->cloneTreePure(false)};
        eqp->user1(true);
        return eqp;
    }

    // The value a dist constrains, random-dependent only where it is, as a state value it
    // names, such as a non-rand member of a rand object, is not solved for
    static AstNodeExpr* newDistExprp(const AstDist* distp) {
        AstNodeExpr* const exprp = distp->exprp()->cloneTreePure(false);
        exprp->user1(distp->exprp()->user1());
        return exprp;
    }
    // Hard constraint that the dist value stays inside the union of its ranges
    // (IEEE 1800-2023 18.5.3: values outside the set must never appear).
    AstConstraintExpr* buildDistMembership(AstDist* distp,
                                           const std::vector<DistBucket>& buckets) {
        FileLine* const fl = distp->fileline();
        AstNodeExpr* unionExprp = nullptr;
        for (const auto& bucket : buckets) {
            AstNodeExpr* const memberp = newDistMembershipTerm(distp, bucket.rangep);
            if (!unionExprp) {
                unionExprp = memberp;
            } else {
                unionExprp = new AstLogOr{fl, memberp, unionExprp};
                unionExprp->user1(true);
            }
        }
        return new AstConstraintExpr{fl, unionExprp};
    }

    // Gate junction with constants folded and identical terms merged.
    AstNodeExpr* newGateJoin(FileLine* fl, AstNodeExpr* ap, AstNodeExpr* bp, bool isAnd) {
        if (ap->sameTree(bp)) {
            VL_DO_DANGLING(pushDeletep(bp), bp);
            return ap;
        }
        if (VN_IS(bp, Const)) std::swap(ap, bp);
        if (VN_IS(ap, Const)) {
            const bool constWins = VN_AS(ap, Const)->isZero() == isAnd;
            if (!constWins) std::swap(ap, bp);
            VL_DO_DANGLING(pushDeletep(bp), bp);
            return ap;
        }
        if (isAnd) return new AstLogAnd{fl, ap, bp};
        return new AstLogOr{fl, ap, bp};
    }
    AstNodeExpr* newGateOr(FileLine* fl, AstNodeExpr* ap, AstNodeExpr* bp) {
        return newGateJoin(fl, ap, bp, false);
    }
    AstNodeExpr* newGateAnd(FileLine* fl, AstNodeExpr* ap, AstNodeExpr* bp) {
        return newGateJoin(fl, ap, bp, true);
    }

    // The rand_mode bit of varp: static class var, owner object's array via the
    // member select, or this object's array.
    AstNodeExpr* newModeBitRead(AstVar* varp, const AstMemberRef* memberRefp, AstVar* randModeVarp,
                                FileLine* fl) {
        AstNodeExpr* arrayp = nullptr;
        if (varp->lifetime().isStatic()) {
            AstClass* const ownerp = VN_CAST(varp->user2p(), Class);
            UASSERT_OBJ(ownerp, varp, "usesMode static var without an owning class");
            AstVar* const smodep = getStaticRandModeVar(ownerp);
            UASSERT_OBJ(smodep, varp, "usesMode static var without a static rand-mode array");
            arrayp = new AstVarRef{fl, VN_AS(smodep->user2p(), NodeModule), smodep, VAccess::READ};
        } else if (memberRefp) {
            AstVar* const memberModep
                = RandModeVars::randModeVarp(VN_AS(varp->user2p(), NodeModule));
            UASSERT_OBJ(memberModep, varp, "usesMode member without a class rand-mode array");
            arrayp = new AstMemberRef{fl, memberRefp->fromp()->cloneTreePure(false), memberModep};
        } else {
            UASSERT_OBJ(randModeVarp, varp, "rand_mode variable without a class mode array");
            arrayp = new AstVarRef{fl, VN_AS(randModeVarp->user2p(), NodeModule), randModeVarp,
                                   VAccess::READ};
        }
        const RandomizeMode rmode = {.asUQuad = varp->user1()};
        AstDynArraySel* const atp = new AstDynArraySel{fl, arrayp, new AstConst{fl, rmode.index}};
        atp->dtypeSetUInt32();
        return atp;
    }

    // The rand_mode bit of one variable access, or a constant when it has none.
    // A non-rand value can never be re-drawn; a non-rand owner level is skipped.
    AstNodeExpr* newVarGate(AstVar* varp, const AstMemberRef* memberRefp, bool ownerLevel,
                            AstVar* randModeVarp, FileLine* fl) {
        if (!isDrawnVar(varp)) { return new AstConst{fl, AstConst::BitTrue{}, ownerLevel}; }
        const RandomizeMode rmode = {.asUQuad = varp->user1()};
        if (!rmode.usesMode) return new AstConst{fl, AstConst::BitTrue{}};
        return newModeBitRead(varp, memberRefp, randModeVarp, fl);
    }

    // Change bit of one variable access, ANDed level by level down the
    // member-select owner path.
    AstNodeExpr* newAccessGate(const AstNode* nodep, bool ownerLevel, AstVar* randModeVarp,
                               FileLine* fl) {
        if (const AstMemberRef* const memberRefp = VN_CAST(nodep, MemberRef)) {
            return newGateAnd(
                fl, newVarGate(memberRefp->varp(), memberRefp, ownerLevel, randModeVarp, fl),
                newAccessGate(memberRefp->fromp(), true, randModeVarp, fl));
        }
        if (const AstNodeVarRef* const refp = VN_CAST(nodep, NodeVarRef)) {
            return newVarGate(refp->varp(), nullptr, ownerLevel, randModeVarp, fl);
        }
        if (const AstNodeSel* const selp = VN_CAST(nodep, NodeSel)) {
            return newAccessGate(selp->fromp(), true, randModeVarp, fl);
        }
        if (distBoundRefsModeVar(nodep)) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: 'rand_mode' on a variable used inside this form of"
                          " 'dist' expression");
        }
        return new AstConst{fl, AstConst::BitTrue{}};
    }

    // Gate of one dist expression node: nonzero while its value can still be
    // freshly drawn. Constant when no runtime rand_mode bit is involved.
    AstNodeExpr* newDistGate(const AstNode* nodep, AstVar* randModeVarp, FileLine* fl) {
        if (VN_IS(nodep, NodeVarRef) || VN_IS(nodep, MemberRef)) {
            return newAccessGate(nodep, false, randModeVarp, fl);
        }
        // A selection is drawn through its base; the index never gates.
        if (const AstNodeSel* const selp = VN_CAST(nodep, NodeSel)) {
            return newDistGate(selp->fromp(), randModeVarp, fl);
        }
        if (const AstSel* const selp = VN_CAST(nodep, Sel)) {
            return newDistGate(selp->fromp(), randModeVarp, fl);
        }
        if (const AstStructSel* const selp = VN_CAST(nodep, StructSel)) {
            return newDistGate(selp->fromp(), randModeVarp, fl);
        }
        // A conditional re-draws through an active selector or the selected arm.
        if (const AstCond* const condp = VN_CAST(nodep, Cond)) {
            AstNodeExpr* const thenGatep = newDistGate(condp->thenp(), randModeVarp, fl);
            AstNodeExpr* const elseGatep = newDistGate(condp->elsep(), randModeVarp, fl);
            AstNodeExpr* armGatep = thenGatep;
            if (thenGatep->sameTree(elseGatep)) {
                VL_DO_DANGLING(pushDeletep(elseGatep), elseGatep);
            } else {
                armGatep
                    = new AstCond{fl, condp->condp()->cloneTreePure(false), thenGatep, elseGatep};
            }
            return newGateOr(fl, newDistGate(condp->condp(), randModeVarp, fl), armGatep);
        }
        if (const AstNodeUniop* const uopp = VN_CAST(nodep, NodeUniop)) {
            return newDistGate(uopp->lhsp(), randModeVarp, fl);
        }
        if (const AstNodeBiop* const bopp = VN_CAST(nodep, NodeBiop)) {
            return newGateOr(fl, newDistGate(bopp->lhsp(), randModeVarp, fl),
                             newDistGate(bopp->rhsp(), randModeVarp, fl));
        }
        if (distBoundRefsModeVar(nodep)) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: 'rand_mode' on a variable used inside this form of"
                          " 'dist' expression");
        }
        // Constants and remaining forms re-draw only if a rand var is inside.
        return new AstConst{fl, AstConst::BitTrue{}, distBoundRefsRandVar(nodep)};
    }

    // Membership union of the dist set, with runtime-zero weights excluded.
    AstConstraintExpr* buildFrozenMembership(AstDist* distp,
                                             const std::vector<DistBucket>& buckets) {
        FileLine* const fl = distp->fileline();
        AstNodeExpr* unionExprp = nullptr;
        for (const auto& bucket : buckets) {
            AstNodeExpr* termp = newDistMembershipTerm(distp, bucket.rangep);
            // A weight that is zero only at runtime excludes the bucket's values too.
            const bool runtimeWeight
                = bucket.weightExprp->exists([](const AstNodeVarRef*) { return true; });
            if (runtimeWeight) {
                AstNeq* const nzp = new AstNeq{fl, bucket.weightExprp->cloneTreePure(false),
                                               new AstConst{fl, AstConst::Unsized64{}, 0}};
                nzp->user1(true);
                termp = new AstLogAnd{fl, termp, nzp};
                termp->user1(true);
            }
            if (unionExprp) {
                unionExprp = new AstLogOr{fl, unionExprp, termp};
                unionExprp->user1(true);
            } else {
                unionExprp = termp;
            }
        }
        return new AstConstraintExpr{fl, unionExprp};
    }

    // Weighted chain while the dist value can still be freshly drawn, membership
    // once it is frozen; membership only when it can never be re-drawn.  Separate
    // items, as an if of both would be one hard constraint, though the chain is soft.
    AstNodeConstraintItem* gateFrozenDist(AstConstraintExpr* chainp, AstDist* distp,
                                          const std::vector<DistBucket>& buckets,
                                          AstVar* randModeVarp) {
        FileLine* const fl = distp->fileline();
        AstNodeExpr* gatep = newDistGate(distp->exprp(), randModeVarp, fl);
        if (VN_IS(gatep, Const)) {
            const bool drawable = !VN_AS(gatep, Const)->isZero();
            VL_DO_DANGLING(pushDeletep(gatep), gatep);
            if (drawable) return chainp;
            VL_DO_DANGLING(pushDeletep(chainp), chainp);
            return buildFrozenMembership(distp, buckets);
        }
        if (gatep->width() > 1) {  // A mode word
            const V3Number zero{fl, gatep->width(), 0};
            gatep = new AstNeq{fl, gatep, new AstConst{fl, zero}};
        }
        AstNodeExpr* const notGatep = new AstLogNot{fl, gatep->cloneTreePure(false)};
        AstLogIf* const softp = new AstLogIf{fl, gatep, chainp->exprp()->unlinkFrBack()};
        softp->dtypeSetBit();
        softp->user1(true);
        chainp->exprp(softp);
        AstNodeConstraintItem* const itemsp = chainp;
        itemsp->addNext(
            new AstConstraintIf{fl, notGatep, buildFrozenMembership(distp, buckets), nullptr});
        return itemsp;
    }

    AstNodeExpr* newUniformRangePick(AstDist* distp, const AstInsideRange* irp) {
        FileLine* const fl = distp->fileline();
        AstNodeExpr* const distExprCopyp = newDistExprp(distp);
        const int distWidth = distp->exprp()->width();
        const AstConst* const lopCp = VN_CAST(irp->lhsp(), Const);
        const AstConst* const hipCp = VN_CAST(irp->rhsp(), Const);
        AstNodeExpr* rangeSzp;
        if (lopCp && hipCp) {
            const uint64_t rsz = hipCp->toUQuad() - lopCp->toUQuad() + 1;
            rangeSzp = new AstConst{fl, AstConst::Unsized64{}, rsz};
        } else {
            const bool isSigned = irp->lhsp()->isSigned();
            AstNodeExpr* const lo64p
                = isSigned ? static_cast<AstNodeExpr*>(
                                 new AstExtendS{fl, irp->lhsp()->cloneTreePure(false), 64})
                           : static_cast<AstNodeExpr*>(
                                 new AstExtend{fl, irp->lhsp()->cloneTreePure(false), 64});
            AstNodeExpr* const hi64p
                = isSigned ? static_cast<AstNodeExpr*>(
                                 new AstExtendS{fl, irp->rhsp()->cloneTreePure(false), 64})
                           : static_cast<AstNodeExpr*>(
                                 new AstExtend{fl, irp->rhsp()->cloneTreePure(false), 64});
            rangeSzp = new AstAdd{fl, new AstConst{fl, AstConst::Unsized64{}, 1ULL},
                                  new AstSub{fl, hi64p, lo64p}};
        }
        AstNodeExpr* const rand64p = new AstRand{fl, nullptr, false};
        rand64p->dtypeSetUInt64();
        AstNodeExpr* const offsetp
            = new AstCCast{fl, new AstModDiv{fl, rand64p, rangeSzp}, distWidth};
        AstNodeExpr* const valuep = new AstAdd{fl, irp->lhsp()->cloneTreePure(false), offsetp};
        AstNodeExpr* const eqp = new AstEq{fl, distExprCopyp, valuep};
        eqp->user1(true);
        return eqp;
    }

    // Soft weighted bucket chain: select a bucket by bucketVar against cumulative weights.
    AstConstraintExpr* buildWeightedBucketChain(AstDist* distp,
                                                const std::vector<DistBucket>& buckets,
                                                AstVar* bucketVarp,
                                                const std::vector<AstNodeExpr*>& cumSums) {
        FileLine* const fl = distp->fileline();
        AstNodeExpr* chainp = nullptr;
        for (int i = static_cast<int>(buckets.size()) - 1; i >= 0; --i) {
            AstNodeExpr* constraintExprp;
            const AstInsideRange* const irp = VN_CAST(buckets[i].rangep, InsideRange);
            if (irp && (distBoundRefsRandVar(irp->lhsp()) || distBoundRefsRandVar(irp->rhsp()))) {
                constraintExprp = newDistRangeMembership(distp, irp);
            } else if (irp) {
                constraintExprp = newUniformRangePick(distp, irp);
            } else {
                AstNodeExpr* const distExprCopyp = newDistExprp(distp);
                constraintExprp
                    = new AstEq{fl, distExprCopyp, buckets[i].rangep->cloneTreePure(false)};
                constraintExprp->user1(true);
            }
            if (!chainp) {
                chainp = constraintExprp;
            } else {
                AstNodeExpr* const condp
                    = new AstLte{fl, new AstVarRef{fl, bucketVarp, VAccess::READ}, cumSums[i]};
                condp->user1(true);
                chainp = new AstCond{fl, condp, constraintExprp, chainp};
                chainp->user1(true);
            }
        }
        AstConstraintExpr* const chainExprp = new AstConstraintExpr{fl, chainp};
        chainExprp->isSoft(true);
        chainExprp->isDistPick(true);
        return chainExprp;
    }

    // Replace AstDist with weighted bucket selection via AstConstraintIf chain.
    // Supports both constant and variable weight expressions.
    void lowerDistConstraints(AstNodeFTask* taskp, AstNodeConstraintItem* constrItemsp,
                              AstVar* randModeVarp, AstConstraintForeach* foreachp = nullptr) {
        // When inside a foreach, bucket preamble stmts are stored in foreachp->user3p()
        // (as a linked list) so visit(AstConstraintForeach*) can inject them into the
        // real AstForeach body. Outside a foreach, they go directly into taskp. The
        // variables are always declared in taskp, assigned before use in each iteration.
        AstNodeStmt* foreachTailp = nullptr;
        auto addStmt = [&](AstNodeStmt* nodep) {
            if (foreachp) {
                if (!foreachTailp) {
                    foreachp->user3p(nodep);
                    foreachTailp = nodep;
                } else {
                    foreachTailp->addNext(nodep);
                    foreachTailp = nodep;
                }
            } else {
                taskp->addStmtsp(nodep);
            }
        };

        for (AstNodeConstraintItem* const itemp : VNList<AstNodeConstraintItem>{constrItemsp}) {
            // dist can appear inside an if/else or foreach constraint.
            if (AstConstraintIf* const cifp = VN_CAST(itemp, ConstraintIf)) {
                lowerDistConstraints(taskp, cifp->thensp(), randModeVarp, foreachp);
                if (cifp->elsesp()) {
                    lowerDistConstraints(taskp, cifp->elsesp(), randModeVarp, foreachp);
                }
                continue;
            }
            if (AstConstraintForeach* const cfep = VN_CAST(itemp, ConstraintForeach)) {
                lowerDistConstraints(taskp, cfep->bodyp(), randModeVarp, cfep);
                continue;
            }

            AstConstraintExpr* const constrExprp = VN_CAST(itemp, ConstraintExpr);
            if (!constrExprp) continue;

            // `cond -> x dist {...}` parses as ConstraintExpr(LogIf(cond, Dist)).
            // This pass only scans ConstraintExpr/If/Foreach for Dist, so lift the
            // LogIf chain into nested ConstraintIf first. Chains like
            // `a -> b -> dist` nest accordingly.
            if (AstLogIf* const topLogIfp = VN_CAST(constrExprp->exprp(), LogIf)) {
                AstNode* chainEndp = topLogIfp->rhsp();
                while (AstLogIf* const innerp = VN_CAST(chainEndp, LogIf)) {
                    chainEndp = innerp->rhsp();
                }
                if (VN_IS(chainEndp, Dist)) {
                    AstConstraintIf* const liftedp = liftLogIfChainToConstraintIf(topLogIfp);
                    constrExprp->replaceWith(liftedp);
                    VL_DO_DANGLING(pushDeletep(constrExprp), constrExprp);
                    lowerDistConstraints(taskp, liftedp->thensp(), randModeVarp, foreachp);
                    continue;
                }
            }

            AstDist* const distp = VN_CAST(constrExprp->exprp(), Dist);
            if (!distp) continue;

            FileLine* const fl = distp->fileline();

            std::vector<DistBucket> buckets = collectDistBuckets(distp);

            if (buckets.empty()) {
                // All weights are zero: dist is vacuously true (unconstrained)
                AstConstraintExpr* const truep
                    = new AstConstraintExpr{fl, new AstConst{fl, AstConst::BitTrue{}}};
                constrExprp->replaceWith(truep);
                VL_DO_DANGLING(pushDeletep(constrExprp), constrExprp);
                continue;
            }

            AstConstraintExpr* const membershipp = buildDistMembership(distp, buckets);
            // A soft dist, as of a default other constraints may override, is soft throughout
            membershipp->isSoft(constrExprp->isSoft());

            // Build totalWeight expression: w[0] + w[1] + ... + w[N-1]
            AstNodeExpr* totalWeightExprp = nullptr;
            for (auto& bucket : buckets) {
                if (!totalWeightExprp) {
                    totalWeightExprp = bucket.weightExprp->cloneTreePure(false);
                } else {
                    totalWeightExprp = new AstAdd{fl, totalWeightExprp,
                                                  bucket.weightExprp->cloneTreePure(false)};
                    totalWeightExprp->dtypeSetUInt64();
                }
            }

            // Store totalWeight in temp var (evaluated once, used twice)
            const int distId = m_distNum++;
            const std::string totalName = "__Vdist_total" + cvtToStr(distId);
            AstVar* const totalVarp
                = new AstVar{fl, VVarType::BLOCKTEMP, totalName, taskp->findUInt64DType()};
            totalVarp->noSubst(true);
            totalVarp->lifetime(VLifetime::AUTOMATIC_EXPLICIT);
            totalVarp->funcLocal(true);
            totalVarp->isInternal(true);
            taskp->addDeclsp(totalVarp);
            addStmt(
                new AstAssign{fl, new AstVarRef{fl, totalVarp, VAccess::WRITE}, totalWeightExprp});

            // bucketVar = (rand64() % totalWeight) + 1
            const std::string bucketName = "__Vdist_bucket" + cvtToStr(distId);
            AstVar* const bucketVarp
                = new AstVar{fl, VVarType::BLOCKTEMP, bucketName, taskp->findUInt64DType()};
            bucketVarp->noSubst(true);
            bucketVarp->lifetime(VLifetime::AUTOMATIC_EXPLICIT);
            bucketVarp->funcLocal(true);
            bucketVarp->isInternal(true);
            taskp->addDeclsp(bucketVarp);

            AstNodeExpr* const randp = new AstRand{fl, nullptr, false};
            randp->dtypeSetUInt64();
            addStmt(new AstAssign{
                fl, new AstVarRef{fl, bucketVarp, VAccess::WRITE},
                new AstAdd{
                    fl, new AstConst{fl, AstConst::Unsized64{}, 1},
                    new AstModDiv{fl, randp, new AstVarRef{fl, totalVarp, VAccess::READ}}}});

            // Build cumulative sum expressions forward: cumSum[i] = w[0]+...+w[i]
            std::vector<AstNodeExpr*> cumSums;
            AstNodeExpr* runningSump = nullptr;
            for (size_t i = 0; i < buckets.size(); ++i) {
                if (!runningSump) {
                    runningSump = buckets[i].weightExprp->cloneTreePure(false);
                } else {
                    runningSump = new AstAdd{fl, runningSump,
                                             buckets[i].weightExprp->cloneTreePure(false)};
                    runningSump->dtypeSetUInt64();
                }
                cumSums.push_back(runningSump->cloneTreePure(true));
            }

            AstNodeConstraintItem* const chainp
                = gateFrozenDist(buildWeightedBucketChain(distp, buckets, bucketVarp, cumSums),
                                 distp, buckets, randModeVarp);

            constrExprp->replaceWith(chainp);
            VL_DO_DANGLING(pushDeletep(constrExprp), constrExprp);
            // Hard membership precedes the soft bucket chain in the constraint list.
            chainp->addHereThisAsNext(membershipp);

            // Clean up nodes used only as clone templates (never inserted into tree)
            for (auto& bucket : buckets) {
                VL_DO_DANGLING(pushDeletep(bucket.weightExprp), bucket.weightExprp);
            }
            VL_DO_DANGLING(pushDeletep(runningSump), runningSump);
            // Last cumSum is unused (last bucket is unconditional default)
            pushDeletep(cumSums.back());
        }
    }

    // Add write_var calls for each array element after resizing it with array-size constraint
    void addArrayElemRefresh(FileLine* const fl, AstVar* const arrVarp, AstFunc* const randomizep,
                             AstVar* const genp) {
        AstNodeModule* const genModp = VN_AS(genp->user2p(), NodeModule);
        // Array elements of class data type are passed to the solver as separate
        // variables, so passing the original array variable is redundant, because it
        // won't be referenced
        if (VN_IS(SmtUtil::arrayElementDTypep(arrVarp->dtypep()), ClassRefDType)) return;
        const uint32_t unpackedDims = arrVarp->dtypep()->dimensions(false).second;
        AstCMethodHard* const methodp
            = new AstCMethodHard{fl, new AstVarRef{fl, genModp, genp, VAccess::READWRITE},
                                 VCMethod::RANDOMIZER_WRITE_VAR};
        methodp->dtypeSetVoid();

        AstNodeModule* const classp = VN_AS(arrVarp->user2p(), NodeModule);
        AstVarRef* const varRefp = new AstVarRef{fl, classp, arrVarp, VAccess::WRITE};
        varRefp->classOrPackagep(classp);
        methodp->addPinsp(varRefp);

        const size_t width = SmtUtil::arrayElementDTypep(arrVarp->dtypep())->width();

        methodp->addPinsp(new AstConst{fl, AstConst::Unsized64{}, width});
        AstNodeExpr* const varnamep
            = new AstCExpr{fl, AstCExpr::Pure{}, "\"" + arrVarp->name() + "\"", arrVarp->width()};
        varnamep->dtypep(arrVarp->dtypep());
        methodp->addPinsp(varnamep);
        methodp->addPinsp(new AstConst{fl, AstConst::Unsized64{}, unpackedDims});
        const RandomizeMode rmode = {.asUQuad = arrVarp->user1()};
        if (rmode.usesMode) {
            methodp->addPinsp(new AstConst{fl, AstConst::Unsized64{}, rmode.index});
        }

        randomizep->addStmtsp(SmtUtil::makeRegistrationStmts(methodp));
    }

    // Pin the solver variable 'name' to the value of valuep
    static AstNodeStmt* newPinp(FileLine* const fl, AstVar* const genp, const std::string& name,
                                AstNodeExpr* const valuep) {
        AstNodeModule* const genModp = VN_AS(genp->user2p(), NodeModule);
        AstCMethodHard* const pinp
            = new AstCMethodHard{fl, new AstVarRef{fl, genModp, genp, VAccess::READWRITE},
                                 VCMethod::RANDOMIZER_PIN_VAR};
        pinp->dtypeSetVoid();
        AstCExpr* const namep = new AstCExpr{fl, AstCExpr::Pure{}, "\"" + name + "\""};
        namep->dtypeSetUInt32();
        pinp->addPinsp(namep);
        pinp->addPinsp(
            new AstConst{fl, AstConst::Unsized64{}, static_cast<uint64_t>(valuep->width())});
        pinp->addPinsp(valuep);
        return pinp->makeStmt();
    }
    AstNodeStmt* newPinSizeVariable(FileLine* const fl, AstVar* const arrVarp,
                                    AstVar* const genp) {
        AstVar* const sizeVarp = VN_AS(arrVarp->user4p(), Var);
        // sizeVarp may live in a base class when the constrained array is inherited; route the
        // reference through its declaring class so V3Scope can resolve it.
        AstVarRef* const sizeVarRefp = new AstVarRef{fl, sizeVarp, VAccess::READ};
        sizeVarRefp->classOrPackagep(VN_AS(sizeVarp->user2p(), NodeModule));
        return newPinp(fl, genp, sizeVarp->name(), sizeVarRefp);
    }
    // Pin the size variable of each array reached through object handles to the array's size,
    // where no handle on the way is null; if frozenOnly, only where its rand_mode is off
    void addHandleSizePins(AstFunc* const randomizep, const HandleSizeRefs& arrRefs,
                           AstVar* const genp, const bool frozenOnly) {
        for (const auto& nameRef : arrRefs) {
            AstVar* const arrVarp = nameRef.second->varp();
            const RandomizeMode rmode = {.asUQuad = arrVarp->user1()};
            if (frozenOnly && !rmode.usesMode) continue;
            FileLine* const fl = nameRef.second->fileline();
            AstMemberRef* const arrRefp = nameRef.second->cloneTree(false);
            AstNodeExpr* const notNullp = SmtUtil::newHandlesNotNullp(arrRefp);
            AstNodeExpr* const modep
                = frozenOnly ? newModeBitRead(arrVarp, arrRefp, nullptr, fl) : nullptr;
            AstCMethodHard* const sizep = new AstCMethodHard{fl, arrRefp, VCMethod::DYN_SIZE};
            sizep->dtypeSetInt();
            AstNodeStmt* stmtp = newPinp(fl, genp, nameRef.first, sizep);
            if (modep) stmtp = new AstIf{fl, new AstLogNot{fl, modep}, stmtp};
            randomizep->addStmtsp(new AstIf{fl, notNullp, stmtp});
        }
    }

    void addFrozenSizePin(FileLine* const fl, AstVar* const arrVarp, AstFunc* const randomizep,
                          AstVar* const genp, AstVar* const randModeVarp) {
        const RandomizeMode rmode = {.asUQuad = arrVarp->user1()};
        if (!rmode.usesMode) return;
        AstVar* const sizeVarp = VN_AS(arrVarp->user4p(), Var);
        AstNodeModule* const arrClassp = VN_AS(arrVarp->user2p(), NodeModule);
        AstNodeModule* const sizeClassp = VN_AS(sizeVarp->user2p(), NodeModule);
        AstVarRef* const sizeWritep = new AstVarRef{fl, sizeClassp, sizeVarp, VAccess::WRITE};
        const VCMethod sizeMethod = VN_IS(arrVarp->dtypep()->skipRefp(), AssocArrayDType)
                                        ? VCMethod::ASSOC_SIZE
                                        : VCMethod::DYN_SIZE;
        AstCMethodHard* const currentSizep = new AstCMethodHard{
            fl, new AstVarRef{fl, arrClassp, arrVarp, VAccess::READ}, sizeMethod};
        currentSizep->dtypep(sizeVarp->dtypep());
        randomizep->addStmtsp(new AstAssign{fl, sizeWritep, currentSizep});
        AstNodeExpr* const modep = newModeBitRead(arrVarp, nullptr, randModeVarp, fl);
        randomizep->addStmtsp(
            new AstIf{fl, new AstLogNot{fl, modep}, newPinSizeVariable(fl, arrVarp, genp)});
    }

    void collectSizeConstrainedArrays(AstClass* classp,
                                      VInsertionSet<AstVar*>& sizeArrayVars) const {
        while (classp) {
            const auto sizeArraysIt = m_sizeConstrainedArrays.find(classp);
            if (sizeArraysIt != m_sizeConstrainedArrays.end()) {
                sizeArrayVars.insert(sizeArraysIt->second.begin(), sizeArraysIt->second.end());
            }
            classp = classp->extendsp() ? classp->extendsp()->classp() : nullptr;
        }
    }

    static AstVar* newOkVarp(AstFunc* const randomizep, const char* const name) {
        AstVar* const varp = new AstVar{randomizep->fileline(), VVarType::BLOCKTEMP, name,
                                        randomizep->findBasicDType(VBasicDTypeKwd::BIT)};
        varp->funcLocal(true);
        randomizep->addDeclsp(varp);
        return varp;
    }
    static AstCExpr* newSolverCallp(AstVar* const genp) {
        AstCExpr* const callp = new AstCExpr{genp->fileline()};
        callp->dtypeSetBit();
        callp->add(new AstVarRef{genp->fileline(), VN_CAST(genp->user2p(), NodeModule), genp,
                                 VAccess::READWRITE});
        callp->add(".next(__Vm_rng)");
        return callp;
    }

    AstVar* addSizeSolvep(AstFunc* const randomizep, AstVar* const genp,
                          AstVar* const randModeVarp, const VInsertionSet<AstVar*>& sizeArrayVars,
                          const HandleSizeRefs& handleSizeRefs) {
        FileLine* const fl = randomizep->fileline();
        AstVar* const sizeOkVarp = new AstVar{fl, VVarType::BLOCKTEMP, "__Vsize_ok",
                                              randomizep->findBasicDType(VBasicDTypeKwd::BIT)};
        sizeOkVarp->funcLocal(true);
        randomizep->addDeclsp(sizeOkVarp);
        // A disabled array keeps its current size. Pin its size proxy before solving so
        // an incompatible size constraint fails instead of resizing the frozen array.
        for (AstVar* const arrVarp : sizeArrayVars) {
            addFrozenSizePin(fl, arrVarp, randomizep, genp, randModeVarp);
        }
        addHandleSizePins(randomizep, handleSizeRefs, genp, true);
        randomizep->addStmtsp(new AstAssign{fl, new AstVarRef{fl, sizeOkVarp, VAccess::WRITE},
                                            newSolverCallp(genp)});
        return sizeOkVarp;
    }

    // Rebuild constraints after resize
    void addConstraintRebuild(AstFunc* const randomizep, AstVar* const setupGenp,
                              AstVar* const solveGenp, const VInsertionSet<AstVar*>& sizeArrayVars,
                              const HandleSizeRefs& handleSizeRefs,
                              AstNodeStmt* const setupStmtsp) {
        FileLine* const fl = randomizep->fileline();
        for (AstVar* const arrVarp : sizeArrayVars) {
            addArrayElemRefresh(fl, arrVarp, randomizep, setupGenp);
        }
        randomizep->addStmtsp(implementConstraintsClear(fl, setupGenp));
        randomizep->addStmtsp(setupStmtsp);
        for (AstVar* const arrVarp : sizeArrayVars) {
            randomizep->addStmtsp(newPinSizeVariable(fl, arrVarp, solveGenp));
        }
        addHandleSizePins(randomizep, handleSizeRefs, solveGenp, false);
    }

    // Replace '.size()' of an element of a constrained dynamic array or queue with an element
    // of a variable holding the sizes of the array's elements, solved once the array is sized.
    // The setup building the constraint marks the element as named, as only named elements are
    // resized (IEEE 1800-2023 18.4).
    void lowerInnerSize(AstClass* const classp, AstConstraint* const constrp,
                        AstCMethodHard* const nodep) {
        AstNodeSel* const selp = VN_CAST(nodep->fromp(), NodeSel);
        const AstQueueSel* const queueSelp = VN_CAST(selp, QueueSel);
        if (nodep->method() != VCMethod::DYN_SIZE || !selp
            || !(VN_IS(selp, DynArraySel) || (queueSelp && !queueSelp->fromBack())))
            return;
        AstVarRef* const arrRefp = VN_CAST(selp->fromp(), VarRef);
        if (!arrRefp) return;
        FileLine* const fl = nodep->fileline();
        AstVar* const arrVarp = arrRefp->varp();
        InnerSized& inner = m_innerSizeVars[arrVarp];
        if (!inner.m_arrp) {
            const auto newDynArrayDTypep = [fl](AstNodeDType* const subDTypep) {
                AstDynArrayDType* const dtypep = new AstDynArrayDType{fl, subDTypep};
                dtypep->dtypep(dtypep);
                v3Global.rootp()->typeTablep()->addTypesp(dtypep);
                return dtypep;
            };
            inner.m_arrp = arrVarp;
            inner.m_sizesp = newMemberVarp(classp, "__V" + arrVarp->name() + "_inner_size",
                                           newDynArrayDTypep(nodep->findIntDType()));
            inner.m_resizedp = newMemberVarp(classp, "__V" + arrVarp->name() + "_resized",
                                             nodep->findBitDType());
            inner.m_namedp = newMemberVarp(classp, "__V" + arrVarp->name() + "_inner_named",
                                           newDynArrayDTypep(nodep->findBitDType()));
            m_innerSizedArrays[classp].push_back(inner);
        }
        if (m_rangedSizes.emplace(constrp, inner.m_sizesp).second) {
            // Keep each solved size to the sizes the elements can have
            AstVar* const indexVarp
                = new AstVar{fl, VVarType::BLOCKTEMP, "__V" + arrVarp->name() + "_index",
                             nodep->findIntDType()};
            indexVarp->lifetime(VLifetime::AUTOMATIC_EXPLICIT);
            AstVarRef* const sizesRefp = newMemberRefp(fl, inner.m_sizesp, VAccess::READ);
            sizesRefp->user1(true);
            AstDynArraySel* const elemSizep
                = new AstDynArraySel{fl, sizesRefp, new AstVarRef{fl, indexVarp, VAccess::READ}};
            elemSizep->user1(true);
            AstForeachHeader* const headerp = new AstForeachHeader{
                fl, newMemberRefp(fl, inner.m_sizesp, VAccess::READ), indexVarp};
            constrp->addItemsp(new AstConstraintForeach{
                fl, headerp,
                newSizeRangep(fl, elemSizep, arrVarp->dtypep()->skipRefp()->subDTypep())});
        }
        AstVarRef* const sizesRefp = newMemberRefp(fl, inner.m_sizesp, VAccess::READ);
        sizesRefp->user1(true);
        AstDynArraySel* const solvedp
            = new AstDynArraySel{fl, sizesRefp, selp->bitp()->cloneTree(false)};
        solvedp->user1(true);
        // The current size, a state value, so not lowered here again
        AstCMethodHard* const currentp = nodep->cloneTree(false);
        currentp->user1(false);
        currentp->fromp()->user1(false);
        AstAssign* const markp = new AstAssign{
            fl,
            new AstDynArraySel{fl, newMemberRefp(fl, inner.m_namedp, VAccess::WRITE),
                               selp->bitp()->cloneTree(false)},
            new AstConst{fl, AstConst::BitTrue{}}};
        AstCond* const sizep = new AstCond{
            fl, new AstExprStmt{fl, markp, newMemberRefp(fl, inner.m_resizedp, VAccess::READ)},
            currentp, solvedp};
        sizep->user1(true);
        nodep->replaceWith(sizep);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
    }
    std::vector<InnerSized> collectInnerSizedArrays(AstClass* classp) const {
        std::vector<InnerSized> arrays;
        for (; classp; classp = classp->extendsp() ? classp->extendsp()->classp() : nullptr) {
            const auto it = m_innerSizedArrays.find(classp);
            if (it != m_innerSizedArrays.end()) {
                arrays.insert(arrays.end(), it->second.begin(), it->second.end());
            }
        }
        return arrays;
    }
    AstVar* newMemberVarp(AstClass* const classp, const std::string& name,
                          AstNodeDType* const dtypep) {
        AstVar* const varp = new AstVar{classp->fileline(), VVarType::MEMBER, name, dtypep};
        classp->addMembersp(varp);
        m_memberMap.insert(classp, varp);
        varp->user2p(classp);
        return varp;
    }
    // Reference to a class member, through its declaring class so V3Scope resolves it
    static AstVarRef* newMemberRefp(FileLine* const fl, AstVar* const varp, const VAccess access) {
        AstNodeModule* const classp = VN_AS(varp->user2p(), NodeModule);
        AstVarRef* const refp = new AstVarRef{fl, classp, varp, access};
        refp->classOrPackagep(classp);
        return refp;
    }
    // Size each array's element lists of inner sizes, and of no element named yet, to the array
    static AstNodeStmt* newInnerSizesResizesp(FileLine* const fl,
                                              const std::vector<InnerSized>& arrays) {
        AstNodeStmt* stmtsp = nullptr;
        for (const InnerSized& inner : arrays) {
            const auto newResizep = [&](AstVar* const listVarp, const VCMethod method) {
                AstCMethodHard* const sizep = new AstCMethodHard{
                    fl, newMemberRefp(fl, inner.m_arrp, VAccess::READ), VCMethod::DYN_SIZE};
                sizep->dtypeSetInt();
                AstCMethodHard* const resizep = new AstCMethodHard{
                    fl, newMemberRefp(fl, listVarp, VAccess::WRITE), method, sizep};
                resizep->dtypeSetVoid();
                return resizep->makeStmt();
            };
            stmtsp = AstNode::addNext(stmtsp, newResizep(inner.m_sizesp, VCMethod::DYN_RESIZE));
            stmtsp = AstNode::addNext(stmtsp, newResizep(inner.m_namedp, VCMethod::DYN_RENEW));
        }
        return stmtsp;
    }
    // Set the resizing bit of the array arrRefp refers to, where no handle on the way is null
    AstNodeStmt* newSetResizingp(AstNodeExpr* const arrRefp, const bool resizing) {
        FileLine* const fl = arrRefp->fileline();
        const AstMemberRef* const memberRefp = VN_CAST(arrRefp, MemberRef);
        AstVar* const arrVarp = memberRefp ? memberRefp->varp() : VN_AS(arrRefp, VarRef)->varp();
        AstVar* const bitVarp = SmtUtil::getCreateResizingVarp(m_memberMap, arrVarp);
        AstNodeStmt* const setp = new AstAssign{fl, buildMemberRefExprp(arrRefp, bitVarp),
                                                new AstConst{fl, AstConst::BitTrue{}, resizing}};
        if (!memberRefp) return setp;
        return new AstIf{fl, SmtUtil::newHandlesNotNullp(arrRefp), setp};
    }
    static AstNodeStmt* newSetResizedp(FileLine* const fl, const InnerSized& inner,
                                       const bool resized) {
        return new AstAssign{fl, newMemberRefp(fl, inner.m_resizedp, VAccess::WRITE),
                             new AstConst{fl, AstConst::BitTrue{}, resized}};
    }
    // Resize each element of each array the setup named the size of to its solved size
    static AstNodeStmt* newElementResizesp(FileLine* const fl,
                                           const std::vector<InnerSized>& arrays) {
        AstNodeStmt* stmtsp = nullptr;
        for (const InnerSized& inner : arrays) {
            AstVar* const indexVarp
                = new AstVar{fl, VVarType::BLOCKTEMP, "__V" + inner.m_arrp->name() + "_index",
                             inner.m_sizesp->findIntDType()};
            const auto newSelp = [&](AstVar* const listVarp) {
                return new AstDynArraySel{fl, newMemberRefp(fl, listVarp, VAccess::READ),
                                          new AstVarRef{fl, indexVarp, VAccess::READ}};
            };
            AstNodeExpr* const elemp
                = VN_IS(inner.m_arrp->dtypep()->skipRefp(), QueueDType)
                      ? static_cast<AstNodeExpr*>(
                            new AstQueueSel{fl, newMemberRefp(fl, inner.m_arrp, VAccess::WRITE),
                                            new AstVarRef{fl, indexVarp, VAccess::READ}})
                      : new AstDynArraySel{fl, newMemberRefp(fl, inner.m_arrp, VAccess::WRITE),
                                           new AstVarRef{fl, indexVarp, VAccess::READ}};
            AstCMethodHard* const resizep
                = new AstCMethodHard{fl, elemp, VCMethod::DYN_RESIZE, newSelp(inner.m_sizesp)};
            resizep->dtypeSetVoid();
            AstForeachHeader* const headerp = new AstForeachHeader{
                fl, newMemberRefp(fl, inner.m_arrp, VAccess::READ), indexVarp};
            AstIf* const ifp = new AstIf{fl, newSelp(inner.m_namedp), resizep->makeStmt()};
            stmtsp = AstNode::addNext(stmtsp, new AstForeach{fl, headerp, ifp});
        }
        return stmtsp;
    }

public:
    // CONSTRUCTORS
    SolverSmtLowering(VMemberMap& memberMap, V3UniqueNames& uniqueNames,
                      const RandModeVars& modeVars, VNDeleter& deleter)
        : V3SolverLowering{memberMap, uniqueNames, modeVars, deleter} {}
    ~SolverSmtLowering() override = default;

    // V3SolverLowering
    void prepareClass(AstClass* classp) override { createRandomGenerator(classp); }
    void startClass(AstClass*) override {
        m_writtenVars.clear();  // Each class has its own set of written variables
    }
    void lowerConstraintMethod(AstNodeModule* modp, AstConstraint* constrp,
                               AstCMethodHard* nodep) override {
        // Replace '.size()' of a constrained array with a solver size variable
        FileLine* const fl = nodep->fileline();
        if (nodep->fromp()->user1() && !SmtUtil::isSolveBeforeItem(nodep)
            && (nodep->method() == VCMethod::ASSOC_SIZE
                || nodep->method() == VCMethod::DYN_SIZE)) {
            AstClass* const classp = VN_AS(modp, Class);
            if (nodep->method() == VCMethod::DYN_SIZE && SmtUtil::isHandleChain(nodep->fromp())) {
                getCreateSetupTaskp(classp, constrp)
                    ->addStmtsp(wrapIfConstraintMode(classp, constrp,
                                                     newSetSizeNamedp(nodep->fromp(), true)));
                AstConstraintExpr* rangep = nullptr;
                if (AstNodeStmt* const resizep
                    = lowerHandleSizep(nodep, m_handleSizeRefs[classp], rangep)) {
                    getCreateResizerTaskp(classp, constrp)->addStmtsp(resizep);
                }
                constrp->addItemsp(rangep);
                return;
            }
            AstVarRef* const queueVarRefp = VN_CAST(nodep->fromp(), VarRef);
            if (!queueVarRefp) {
                lowerInnerSize(classp, constrp, nodep);
                // Otherwise a warning from ConstraintExprVisitor will be thrown
                return;
            }
            AstVar* const queueVarp = queueVarRefp->varp();
            bool wasCreated = false;
            AstVar* const sizeVarp
                = createOrGetSizeVar(classp, queueVarp, fl, nodep->findIntDType(), wasCreated);
            // Associative arrays have no resize(); only generate resize
            // for dynamic arrays and queues
            const bool resizable = !VN_IS(queueVarp->dtypep()->skipRefp(), AssocArrayDType);
            if (wasCreated && resizable) {
                AstVarRef* const sizeVarRefp = new AstVarRef{
                    fl, VN_AS(sizeVarp->user2p(), NodeModule), sizeVarp, VAccess::READ};
                AstCMethodHard* const resizep = new AstCMethodHard{
                    fl, nodep->fromp()->unlinkFrBack(), VCMethod::DYN_RESIZE, sizeVarRefp};
                resizep->dtypep(nodep->findVoidDType());
                getCreateResizerTaskp(classp, constrp)->addStmtsp(new AstStmtExpr{fl, resizep});
            }
            if (m_rangedSizes.emplace(constrp, sizeVarp).second) {
                // Keep the size variable to the sizes the array can have
                constrp->addItemsp(createSizeRangeConstraint(fl, sizeVarp, queueVarp));
                if (resizable) {
                    m_namedSizeArrays[classp].insert(queueVarp);
                    getCreateSetupTaskp(classp, constrp)
                        ->addStmtsp(wrapIfConstraintMode(classp, constrp,
                                                         newSetSizeNamedp(queueVarRefp, true)));
                }
            }
            AstVarRef* const sizeVarRefp = new AstVarRef{fl, VN_AS(sizeVarp->user2p(), NodeModule),
                                                         sizeVarp, VAccess::READ};
            sizeVarRefp->user1(true);
            nodep->replaceWith(sizeVarRefp);
            VL_DO_DANGLING(nodep->deleteTree(), nodep);
        }
    }
    AstNodeExpr* lowerClassRandomize(AstClass* nodep, AstFunc* randomizep, AstVar* randModeVarp,
                                     bool basicFirst) override {
        m_distNum = 0;
        FileLine* const fl = nodep->fileline();
        AstNodeExpr* beginValp = nullptr;
        AstVar* genp = SmtUtil::getRandomGenerator(nodep);
        if (genp) {
            // Phase 1: Process all constraints (create tasks, run ConstraintExprVisitor)
            // Setup task refs are NOT added to setupAllTaskp here -- done in phase 2
            AstTask* const prepareArraysTaskp = createPrepareConstrainedArraysTask(nodep);
            const HandleSizeRefs handleSizeRefs = collectHandleSizeRefs(nodep);
            nodep->foreachMember([&](AstClass* const classp, AstConstraint* const constrp) {
                AstTask* const taskp = getCreateSetupTaskp(classp, constrp);

                if (AstTask* const resizeTaskp = VN_CAST(constrp->user3p(), Task)) {
                    AstTask* const resizeAllTaskp = getCreateAggrResizeTask(nodep);
                    AstTaskRef* const resizeTaskRefp
                        = new AstTaskRef{constrp->fileline(), resizeTaskp};
                    resizeTaskRefp->classOrPackagep(classp);
                    resizeAllTaskp->addStmtsp(resizeTaskRefp->makeStmt());
                }

                if (constrp->itemsp()) expandUniqueElementList(constrp->itemsp());
                if (constrp->itemsp()) {
                    lowerDistConstraints(taskp, constrp->itemsp(), randModeVarp);
                }
                VInsertionSet<AstVar*>& sizeArrays = m_sizeConstrainedArrays[classp];
                if (constrp->itemsp()) {
                    AstBegin* const holderp = SmtUtil::newItemsHolderp(
                        constrp->fileline(), constrp->itemsp()->unlinkFrBackWithNext());
                    taskp->addStmtsp(wrapIfConstraintMode(nodep, constrp, holderp));
                    ConstraintExprVisitor{
                        classp,        m_memberMap,  holderp->declsp(),  nullptr,
                        genp,          randModeVarp, m_writtenVars,      &m_uniqueConstraintId,
                        m_uniqueNames, &sizeArrays,  prepareArraysTaskp, &handleSizeRefs};
                    SmtUtil::replaceWithLowered(holderp);
                }
            });

            // Phase 2: Add setup task refs in depth order (deepest first = lowest priority)
            // Ensures outer-scope soft constraints override inner-scope (IEEE 18.5.13)
            {
                // Count nesting depth by GLOBAL_CONSTRAINT_SEPARATOR occurrences
                const auto constraintDepth = [](const AstConstraint* constrp) {
                    int depth = 0;
                    size_t pos = 0;
                    while ((pos = constrp->name().find(GLOBAL_CONSTRAINT_SEPARATOR, pos))
                           != std::string::npos) {
                        ++depth;
                        pos += std::strlen(GLOBAL_CONSTRAINT_SEPARATOR);
                    }
                    return depth;
                };
                int maxDepth = 0;
                // A constraint is overridden by one of the same name in a derived class
                // (IEEE 1800-2023 18.5.2); members are visited from the base class down
                std::unordered_map<std::string, const AstConstraint*> overridingps;
                nodep->foreachMember([&](AstClass* const, AstConstraint* const constrp) {
                    maxDepth = std::max(maxDepth, constraintDepth(constrp));
                    overridingps[constrp->name()] = constrp;
                });
                AstTask* const setupAllTaskp
                    = SmtUtil::getCreateConstraintSetupFunc(nodep, m_memberMap);
                for (int d = maxDepth; d >= 0; --d) {
                    nodep->foreachMember(
                        [&](AstClass* const classp, AstConstraint* const constrp) {
                            if (constraintDepth(constrp) != d) return;
                            if (overridingps[constrp->name()] != constrp) return;
                            AstTask* const taskp = VN_AS(constrp->user2p(), Task);
                            AstTaskRef* const setupTaskRefp
                                = new AstTaskRef{constrp->fileline(), taskp};
                            setupTaskRefp->classOrPackagep(classp);
                            AstNodeStmt* stmtp = setupTaskRefp->makeStmt();
                            if (AstNodeExpr* const pathp = newClonedFromPathp(classp, constrp)) {
                                stmtp = new AstIf{constrp->fileline(),
                                                  SmtUtil::newHandlesNotNullp(pathp), stmtp};
                                VL_DO_DANGLING(pathp->deleteTree(), pathp);
                            }
                            setupAllTaskp->addStmtsp(stmtp);
                        });
                }
                addUnnamedSizePins(nodep, setupAllTaskp, genp);
            }
            // Save every size-constrained array of the hierarchy to generate array element
            // refresh later
            VInsertionSet<AstVar*> sizeArrayVars;
            if (nodep->extendsp()) {
                collectSizeConstrainedArrays(nodep->extendsp()->classp(), sizeArrayVars);
            }
            randomizep->addStmtsp(implementConstraintsClear(fl, genp));

            const auto sizeArraysIt = m_sizeConstrainedArrays.find(nodep);
            if (sizeArraysIt != m_sizeConstrainedArrays.end()) {
                for (AstVar* const arrVarp : sizeArraysIt->second) sizeArrayVars.insert(arrVarp);
            }
            AstTask* const setupAllTaskp
                = SmtUtil::getCreateConstraintSetupFunc(nodep, m_memberMap);
            // Grow the arrays before the setup registers their elements
            if (!sizeArrayVars.empty() && prepareArraysTaskp->stmtsp()) {
                randomizep->addStmtsp((new AstTaskRef{fl, prepareArraysTaskp})->makeStmt());
            }
            AstTaskRef* const setupTaskRefp = new AstTaskRef{fl, setupAllTaskp};
            randomizep->addStmtsp(setupTaskRefp->makeStmt());

            const std::vector<InnerSized> innerSized = collectInnerSizedArrays(nodep);
            AstTask* const resizeAllTaskp
                = VN_AS(m_memberMap.findMember(nodep, "__Vresize_constrained_arrays"), Task);
            // A resize after __VBasicRand would leave the new elements unrandomized
            if (!sizeArrayVars.empty() || !innerSized.empty() || !handleSizeRefs.empty()
                || (basicFirst && resizeAllTaskp)) {
                m_sizePhaseClasses.insert(nodep);
                AstVar* const sizeOkVarp
                    = addSizeSolvep(randomizep, genp, randModeVarp, sizeArrayVars, handleSizeRefs);
                AstNodeStmt* resizesp = nullptr;
                if (resizeAllTaskp) resizesp = (new AstTaskRef{fl, resizeAllTaskp})->makeStmt();
                resizesp = AstNode::addNextNull(resizesp, newInnerSizesResizesp(fl, innerSized));
                if (resizesp) {
                    randomizep->addStmtsp(
                        new AstIf{fl, new AstVarRef{fl, sizeOkVarp, VAccess::READ}, resizesp});
                }
                for (const InnerSized& inner : innerSized) {
                    addArrayElemRefresh(fl, inner.m_sizesp, randomizep, genp);
                }
                addConstraintRebuild(randomizep, genp, genp, sizeArrayVars, handleSizeRefs,
                                     (new AstTaskRef{fl, setupAllTaskp})->makeStmt());
                // The last solve is in the returned value, as is a single one, so a class
                // basic-randomizing before solving (V3Randomize) does so after the setups
                beginValp = new AstAnd{fl, new AstVarRef{fl, sizeOkVarp, VAccess::READ},
                                       newSolverCallp(genp)};
                if (!innerSized.empty()) {
                    // The elements' sizes are solved now, so the elements are once resized
                    AstVar* const innerOkVarp = newOkVarp(randomizep, "__Vinner_ok");
                    randomizep->addStmtsp(new AstAssign{
                        fl, new AstVarRef{fl, innerOkVarp, VAccess::WRITE}, beginValp});
                    randomizep->addStmtsp(new AstIf{fl,
                                                    new AstVarRef{fl, innerOkVarp, VAccess::READ},
                                                    newElementResizesp(fl, innerSized)});
                    for (const InnerSized& inner : innerSized) {
                        addArrayElemRefresh(fl, inner.m_arrp, randomizep, genp);
                        addArrayElemRefresh(fl, inner.m_sizesp, randomizep, genp);
                        randomizep->addStmtsp(newSetResizedp(fl, inner, true));
                    }
                    addConstraintRebuild(randomizep, genp, genp, sizeArrayVars, handleSizeRefs,
                                         (new AstTaskRef{fl, setupAllTaskp})->makeStmt());
                    // Read by the setups only
                    for (const InnerSized& inner : innerSized) {
                        randomizep->addStmtsp(newSetResizedp(fl, inner, false));
                    }
                    beginValp = new AstAnd{fl, new AstVarRef{fl, innerOkVarp, VAccess::READ},
                                           newSolverCallp(genp)};
                }
            } else {
                beginValp = newSolverCallp(genp);
            }
            if (randModeVarp) {
                AstNodeModule* const randModeClassp = VN_AS(randModeVarp->user2p(), Class);
                AstNodeFTask* const newp
                    = VN_AS(m_memberMap.findMember(randModeClassp, "new"), NodeFTask);
                UASSERT_OBJ(newp, randModeClassp, "No new() in class");
                addSetRandMode(newp, genp, randModeVarp);
            }
            if (AstVar* const staticRandModeVarp = getStaticRandModeVar(nodep)) {
                // Wire the shared static rand_mode queue into the class generator.
                AstNodeFTask* const newp = VN_AS(m_memberMap.findMember(nodep, "new"), NodeFTask);
                UASSERT_OBJ(newp, nodep, "No new() in class");
                addSetStaticRandMode(newp, genp, staticRandModeVarp);
            }
        } else {
            beginValp = new AstConst{fl, AstConst::WidthedValue{}, 32, 1};
        }

        addUpdateRandVarsBody(nodep, randomizep);
        return beginValp;
    }
    void addAfterClassSolve(AstClass* nodep, AstFunc* randomizep) override {
        // Size-only resize fallback (no element constraint, so no two-pass phase).
        // Must run after the solver .next() that sets the size variable.
        if (m_sizePhaseClasses.count(nodep)) return;
        if (AstTask* const resizeAllTaskp
            = VN_AS(m_memberMap.findMember(nodep, "__Vresize_constrained_arrays"), Task)) {
            AstTaskRef* const resizeTaskRefp = new AstTaskRef{nodep->fileline(), resizeAllTaskp};
            randomizep->addStmtsp(resizeTaskRefp->makeStmt());
        }
    }
    void lowerInlineRandomize(AstNodeFTaskRef* nodep, AstClass* classp, AstFunc* randomizeFuncp,
                              AstNode* capturedTreep, const AstVar* thisVarp,
                              AstNodeExpr* basicRandomizeFuncCallp) override {
        AstVar* const classGenp = SmtUtil::getRandomGenerator(classp);
        AstVar* const localGenp
            = new AstVar{nodep->fileline(), VVarType::BLOCKTEMP, "randomizer",
                         classp->findBasicDType(VBasicDTypeKwd::RANDOM_GENERATOR)};
        localGenp->funcLocal(true);

        // Add constraints clearing code
        if (classGenp) {
            randomizeFuncp->addStmtsp(
                implementConstraintsClear(randomizeFuncp->fileline(), classGenp));
        }

        randomizeFuncp->addDeclsp(localGenp);

        // Copy (derive) class constraints if present
        AstNodeStmt* classSetupp = nullptr;
        if (classGenp) {
            AstTask* const constrSetupFuncp
                = SmtUtil::getCreateConstraintSetupFunc(classp, m_memberMap);
            classSetupp = (new AstTaskRef{nodep->fileline(), constrSetupFuncp})->makeStmt();
            randomizeFuncp->addStmtsp(classSetupp);
            randomizeFuncp->addStmtsp(new AstAssign{
                nodep->fileline(), new AstVarRef{nodep->fileline(), localGenp, VAccess::WRITE},
                new AstVarRef{nodep->fileline(), VN_AS(classGenp->user2p(), NodeModule), classGenp,
                              VAccess::READ}});
        }

        // Set rand mode if present (not needed if classGenp exists and was copied)
        AstVar* const randModeVarp = RandModeVars::randModeVarp(classp);
        if (!classGenp && randModeVarp) addSetRandMode(randomizeFuncp, localGenp, randModeVarp);
        if (!classGenp) {
            if (AstVar* const sVarp = getStaticRandModeVar(classp)) {
                addSetStaticRandMode(randomizeFuncp, localGenp, sVarp);
            }
        }

        // Generate constraint setup code and a hardcoded call to the solver
        AstBegin* const holderp = SmtUtil::newItemsHolderp(nodep->fileline(), capturedTreep);
        lowerDistConstraints(randomizeFuncp, VN_AS(holderp->declsp(), NodeConstraintItem),
                             randModeVarp);
        AstBegin* const setupBlockp
            = new AstBegin{nodep->fileline(), "__Vsetup_constraints", holderp, true};
        randomizeFuncp->addStmtsp(setupBlockp);

        // Pre-scan captured tree for .size on dynamic/assoc arrays and replace
        // with size variables, using shared createOrGetSizeVar helper.
        // After CaptureVisitor, fromp() of .size is AstMemberRef (not VarRef),
        // so extract the underlying variable from the MemberRef chain.
        // Collect the class-wide resize call and the with-block's own resize
        // statements to run after a successful solver call.
        AstNodeStmt* resizeStmtsp = nullptr;
        if (AstTask* const resizeAllTaskp
            = VN_AS(m_memberMap.findMember(classp, "__Vresize_constrained_arrays"), Task)) {
            resizeStmtsp = (new AstTaskRef{nodep->fileline(), resizeAllTaskp})->makeStmt();
        }
        HandleSizeRefs handleSizeRefs;  // Of the arrays reached through handles sized here
        AstNodeStmt* resizingsp = nullptr;  // Setting the resizing bits of the arrays sized here
        AstNodeStmt* resizedsp = nullptr;  // Clearing them
        // Arrays whose elements are solved once resized: those sized here, and those the
        // constraints name elements of (ConstraintExprVisitor, collectSizeConstrainedArrays)
        VInsertionSet<AstVar*> allSizeArrays;
        {
            std::vector<AstCMethodHard*> sizeMethodps;
            capturedTreep->foreachAndNext([&](AstCMethodHard* methodp) {
                if ((methodp->method() == VCMethod::DYN_SIZE
                     || methodp->method() == VCMethod::ASSOC_SIZE)
                    && !SmtUtil::isSolveBeforeItem(methodp)) {
                    sizeMethodps.push_back(methodp);
                }
            });
            for (AstCMethodHard* const methodp : sizeMethodps) {
                // Extract array variable from fromp (VarRef or MemberRef after capture)
                AstVar* arrVarp = nullptr;
                AstNodeExpr* const rootExprp = methodp->fromp();
                if (AstMemberRef* memberRefp = VN_CAST(rootExprp, MemberRef)) {
                    arrVarp = memberRefp->varp();
                    while (VN_IS(memberRefp->fromp(), MemberRef)) {
                        memberRefp = VN_CAST(memberRefp->fromp(), MemberRef);
                    }
                    // Only variables that are part of object that randomize is called on shall be
                    // randomized (18.6.1), skip randomization if deepest variable is reference to
                    // __Vthis
                    const AstNodeExpr* const fromp = memberRefp->fromp();
                    if (const AstVarRef* const varRefp = VN_CAST(fromp, VarRef)) {
                        if (varRefp->varp() == thisVarp) continue;
                    } else {
                        fromp->v3warn(E_UNSUPPORTED, "Unsupported: Unsupported size constraint "
                                                     "inside 'with' statement of type "
                                                         << fromp->dtypep()->prettyTypeNameQ());
                    }
                } else if (AstVarRef* const varRefp = VN_CAST(rootExprp, VarRef)) {
                    arrVarp = varRefp->varp();
                }
                if (!arrVarp) continue;
                // Only a random array's size is solved, as in lowerConstraintMethod: one named
                // through a non-rand handle or a caller's variable is state (IEEE 1800-2023 18.4)
                if (!rootExprp->user1()) continue;
                // Do not randomize associative array size (IEEE 18.4)
                if (VN_IS(arrVarp->dtypep()->skipRefp(), AssocArrayDType)) continue;
                if (SmtUtil::isHandleChain(rootExprp)) {
                    AstConstraintExpr* rangep = nullptr;
                    if (AstNodeStmt* const resizep
                        = lowerHandleSizep(methodp, handleSizeRefs, rangep)) {
                        resizeStmtsp = AstNode::addNext(resizeStmtsp, resizep);
                    }
                    capturedTreep->addNext(rangep);
                    continue;
                }
                FileLine* const fl = methodp->fileline();
                bool wasCreated = false;
                AstClass* const varClassp = VN_AS(arrVarp->user2p(), Class);
                AstVar* const sizeVarp = createOrGetSizeVar(varClassp, arrVarp, fl,
                                                            methodp->findIntDType(), wasCreated);
                // arrVarp and sizeVarp may live in a base class when the
                // array is inherited; route VarRefs through their declaring
                // class so V3Scope can resolve them. Each with-block resizes the array, also
                // when the size variable came from another one.
                if (allSizeArrays.insert(arrVarp)) {
                    AstNodeExpr* const resizeVarRefp = buildMemberRefExprp(rootExprp, arrVarp);
                    AstNodeExpr* const sizeExprp = buildMemberRefExprp(rootExprp, sizeVarp);
                    // Append the size range constraint so ConstraintExprVisitor processes it
                    capturedTreep->addNext(
                        createSizeRangeConstraint(fl, sizeVarp, arrVarp, rootExprp));
                    AstCMethodHard* const resizep
                        = new AstCMethodHard{fl, resizeVarRefp, VCMethod::DYN_RESIZE, sizeExprp};
                    resizep->dtypep(methodp->findVoidDType());
                    resizeStmtsp = AstNode::addNext(resizeStmtsp, new AstStmtExpr{fl, resizep});
                    if (classSetupp) {
                        resizingsp
                            = AstNode::addNext(resizingsp, newSetResizingp(rootExprp, true));
                        resizedsp = AstNode::addNext(resizedsp, newSetResizingp(rootExprp, false));
                        // Its size is solved, so the class's setup does not pin it
                        resizingsp
                            = AstNode::addNext(resizingsp, newSetSizeNamedp(rootExprp, true));
                        resizedsp
                            = AstNode::addNext(resizedsp, newSetSizeNamedp(rootExprp, false));
                    }
                }
                AstNodeExpr* const sizeNodeExprp = buildMemberRefExprp(rootExprp, sizeVarp);
                methodp->replaceWith(sizeNodeExprp);
                VL_DO_DANGLING(methodp->deleteTree(), methodp);
            }
        }
        if (classSetupp) {
            for (const auto& nameRef : handleSizeRefs) {
                resizingsp = AstNode::addNext(resizingsp, newSetResizingp(nameRef.second, true));
                resizedsp = AstNode::addNext(resizedsp, newSetResizingp(nameRef.second, false));
                resizingsp = AstNode::addNext(resizingsp, newSetSizeNamedp(nameRef.second, true));
                resizedsp = AstNode::addNext(resizedsp, newSetSizeNamedp(nameRef.second, false));
            }
            // The class's constraints leave out the reductions of these arrays in the solve
            // of their sizes, and its setup does not pin the sizes
            if (resizingsp) classSetupp->addHereThisAsNext(resizingsp);
        }

        // A pristine copy of the with-block's own constraint tree, taken before any
        // mutation, in case a size phase (below) needs to re-lower it a second time
        // against post-resize arrays.
        AstBegin* const capturedClonep = holderp->cloneTree(false);

        HandleSizeRefs allHandleSizeRefs = collectHandleSizeRefs(classp);
        allHandleSizeRefs.insert(handleSizeRefs.begin(), handleSizeRefs.end());
        expandUniqueElementList(holderp->declsp());
        ConstraintExprVisitor{
            classp,        m_memberMap,    holderp->declsp(), setupBlockp,
            localGenp,     randModeVarp,   m_writtenVars,     &m_uniqueConstraintId,
            m_uniqueNames, &allSizeArrays, nullptr,           &allHandleSizeRefs};
        SmtUtil::replaceWithLowered(holderp);

        // A with-block touching a size-constrained array (class-level, or made so by
        // its own inline .size()==expr above) needs the same two-phase solve as the
        // plain randomize() path above: solve once to pin down sizes, resize, then
        // rebuild and solve again so unique{}/element constraints see the arrays'
        // final (post-resize) length rather than their pre-solve (usually empty) one.
        // So does any other resize, as __VBasicRand fills the new elements after it.
        FileLine* const fl = nodep->fileline();
        collectSizeConstrainedArrays(classp, allSizeArrays);
        const bool needsSizePhase
            = resizeStmtsp || !allSizeArrays.empty() || !allHandleSizeRefs.empty();
        AstVar* const retVarp = randomizeFuncp->fvarp();

        if (needsSizePhase) {
            AstVar* const finalOkVarp = new AstVar{fl, VVarType::BLOCKTEMP, "__Vfinal_ok",
                                                   classp->findBasicDType(VBasicDTypeKwd::BIT)};
            finalOkVarp->funcLocal(true);
            randomizeFuncp->addDeclsp(finalOkVarp);

            // First pass: solve to determine sizes
            AstVar* const sizeOkVarp = addSizeSolvep(randomizeFuncp, localGenp, randModeVarp,
                                                     allSizeArrays, allHandleSizeRefs);

            // Resize constrained arrays before rebuilding constraints: both any
            // class-wide resize task (class-level size constraints) and this
            // with-block's own inline-size resize statements.
            if (resizeStmtsp) {
                AstIf* const ifp
                    = new AstIf{fl, new AstVarRef{fl, sizeOkVarp, VAccess::READ}, resizeStmtsp};
                randomizeFuncp->addStmtsp(ifp);
            }
            if (resizedsp) randomizeFuncp->addStmtsp(resizedsp);

            // Clear this call's constraints, then rebuild them fresh against the
            // resized arrays: the class's own constraints (re-copied from a freshly
            // re-run class setup, if any), and this with-block's own constraints
            // (re-lowered from the pristine clone snapshotted above).
            {
                AstCMethodHard* const clearp
                    = new AstCMethodHard{fl, new AstVarRef{fl, localGenp, VAccess::READWRITE},
                                         VCMethod::RANDOMIZER_CLEARCONSTRAINTS};
                clearp->dtypeSetVoid();
                randomizeFuncp->addStmtsp(clearp->makeStmt());
            }
            if (classGenp) {
                randomizeFuncp->addStmtsp(implementConstraintsClear(fl, classGenp));
                AstTask* const constrSetupFuncp2
                    = SmtUtil::getCreateConstraintSetupFunc(classp, m_memberMap);
                randomizeFuncp->addStmtsp((new AstTaskRef{fl, constrSetupFuncp2})->makeStmt());
                randomizeFuncp->addStmtsp(
                    new AstAssign{fl, new AstVarRef{fl, localGenp, VAccess::WRITE},
                                  new AstVarRef{fl, VN_AS(classGenp->user2p(), NodeModule),
                                                classGenp, VAccess::READ}});
            }

            // Refresh array element tables after resize, on localGenp -- AFTER the
            // classGenp copy above, so this overwrites whatever (possibly now-stale,
            // pre-resize) entry that copy brought in. write_var's compile-time,
            // once-ever registration (AstVar::user3()) does not re-run on the second
            // lowering pass below, so it is redone here by hand, same as the
            // class-level pattern above.
            for (AstVar* const arrVarp : allSizeArrays) {
                // The size var itself needs write_var'ing here too, unconditionally:
                // the pin below always references it by name, but nothing else in
                // THIS with-block's own (re-)lowered tree is guaranteed to touch it --
                // unlike the class-level pattern, where the class's constraint setup
                // always re-asserts the arr.size() == expr equality (and so always
                // write_vars the size var as a side effect), a with-block that adds
                // unique{} to an array sized by a *different* call/constraint has no
                // size-var reference of its own to trigger that.
                if (AstVar* const sizeVarp = VN_CAST(arrVarp->user4p(), Var)) {
                    AstCMethodHard* const sizeMethodp
                        = new AstCMethodHard{fl, new AstVarRef{fl, localGenp, VAccess::READWRITE},
                                             VCMethod::RANDOMIZER_WRITE_VAR};
                    sizeMethodp->dtypeSetVoid();
                    AstNodeModule* const sizeClassp = VN_AS(sizeVarp->user2p(), NodeModule);
                    AstVarRef* const sizeVarRefp
                        = new AstVarRef{fl, sizeClassp, sizeVarp, VAccess::WRITE};
                    sizeVarRefp->classOrPackagep(sizeClassp);
                    sizeMethodp->addPinsp(sizeVarRefp);
                    sizeMethodp->addPinsp(new AstConst{fl, AstConst::Unsized64{},
                                                       static_cast<uint64_t>(sizeVarp->width())});
                    AstNodeExpr* const sizeNamep = new AstCExpr{
                        fl, AstCExpr::Pure{}, "\"" + sizeVarp->name() + "\"", sizeVarp->width()};
                    sizeMethodp->addPinsp(sizeNamep);
                    sizeMethodp->addPinsp(new AstConst{fl, AstConst::Unsized64{}, 0});
                    randomizeFuncp->addStmtsp(sizeMethodp->makeStmt());
                }

                addArrayElemRefresh(fl, arrVarp, randomizeFuncp, localGenp);
            }

            expandUniqueElementList(capturedClonep->declsp());
            AstBegin* const elementSetupBlockp
                = new AstBegin{fl, "__Vsetup_constraints", capturedClonep, true};
            randomizeFuncp->addStmtsp(elementSetupBlockp);
            ConstraintExprVisitor{classp,
                                  m_memberMap,
                                  capturedClonep->declsp(),
                                  elementSetupBlockp,
                                  localGenp,
                                  randModeVarp,
                                  m_writtenVars,
                                  &m_uniqueConstraintId,
                                  m_uniqueNames};
            SmtUtil::replaceWithLowered(capturedClonep);

            // Pin the sizes so the final solve can't move them
            for (AstVar* const arrVarp : allSizeArrays) {
                randomizeFuncp->addStmtsp(newPinSizeVariable(fl, arrVarp, localGenp));
            }
            addHandleSizePins(randomizeFuncp, allHandleSizeRefs, localGenp, false);

            // __VBasicRand fills the resized arrays too, then the final solve overrides what
            // it constrains: element values with sizes pinned
            AstVar* const basicOkVarp = newOkVarp(randomizeFuncp, "__Vbasic_ok");
            randomizeFuncp->addStmtsp(new AstAssign{
                fl, new AstVarRef{fl, basicOkVarp, VAccess::WRITE}, basicRandomizeFuncCallp});
            AstCExpr* const solverCall2p = newSolverCallp(localGenp);
            randomizeFuncp->addStmtsp(
                new AstAssign{fl, new AstVarRef{fl, finalOkVarp, VAccess::WRITE}, solverCall2p});

            randomizeFuncp->addStmtsp(new AstAssign{
                fl, new AstVarRef{fl, retVarp, VAccess::WRITE},
                new AstAnd{fl,
                           new AstAnd{fl, new AstVarRef{fl, basicOkVarp, VAccess::READ},
                                      new AstVarRef{fl, sizeOkVarp, VAccess::READ}},
                           new AstVarRef{fl, finalOkVarp, VAccess::READ}}});
        } else {
            VL_DO_DANGLING(capturedClonep->deleteTree(), capturedClonep);

            // Call the solver and set return value
            AstCExpr* const solverCallp = newSolverCallp(localGenp);
            randomizeFuncp->addStmtsp(
                new AstAssign{fl, new AstVarRef{fl, retVarp, VAccess::WRITE},
                              new AstAnd{fl, basicRandomizeFuncCallp, solverCallp}});
        }
    }
    // Replace '.size()' of the dynamic arrays and queues std::randomize randomizes with size
    // variables, solved before the elements. Returns the arrays.
    std::vector<AstVar*> replaceStdRandomizeSizes(AstFunc* const randomizeFuncp,
                                                  AstNode* const capturedTreep) {
        std::vector<AstCMethodHard*> sizeps;
        capturedTreep->foreachAndNext([&](AstCMethodHard* const methodp) {
            if (methodp->method() != VCMethod::DYN_SIZE || SmtUtil::isSolveBeforeItem(methodp))
                return;
            const AstVarRef* const refp = VN_CAST(methodp->fromp(), VarRef);
            if (refp && refp->varp()->isStdRandomizeArg()) sizeps.push_back(methodp);
        });
        std::vector<AstVar*> arrays;
        for (AstCMethodHard* const methodp : sizeps) {
            FileLine* const fl = methodp->fileline();
            AstVar* const arrVarp = VN_AS(methodp->fromp(), VarRef)->varp();
            if (!arrVarp->user4p()) {
                AstVar* const sizeVarp
                    = new AstVar{fl, VVarType::BLOCKTEMP, SmtUtil::sizeVarName(arrVarp),
                                 methodp->findIntDType()};
                sizeVarp->funcLocal(true);
                sizeVarp->setStdRandomizeArg();
                randomizeFuncp->addDeclsp(sizeVarp);
                arrVarp->user4p(sizeVarp);
                arrays.push_back(arrVarp);
                capturedTreep->addNext(createSizeRangeConstraint(fl, sizeVarp, arrVarp));
            }
            AstVarRef* const sizeRefp
                = new AstVarRef{fl, VN_AS(arrVarp->user4p(), Var), VAccess::READ};
            sizeRefp->user1(true);
            methodp->replaceWith(sizeRefp);
            VL_DO_DANGLING(methodp->deleteTree(), methodp);
        }
        return arrays;
    }
    void addStdRandomizeSetup(AstFunc* const randomizeFuncp, AstBegin* const holderp,
                              AstVar* const stdrandp) {
        FileLine* const fl = holderp->fileline();
        AstBegin* const setupBlockp = new AstBegin{fl, "__Vsetup_constraints", holderp, true};
        randomizeFuncp->addStmtsp(setupBlockp);
        expandUniqueElementList(holderp->declsp());
        ConstraintExprVisitor{nullptr,      m_memberMap, holderp->declsp(), setupBlockp,
                              stdrandp,     nullptr,     m_writtenVars,     &m_uniqueConstraintId,
                              m_uniqueNames};
        SmtUtil::replaceWithLowered(holderp);
    }
    // Solve the sizes, resize the arrays to them, then solve again for the elements with the
    // sizes pinned. Returns whether the first solve succeeded.
    AstVar* addStdRandomizeSizeSolve(AstFunc* const randomizeFuncp,
                                     const std::vector<AstVar*>& arrays, AstBegin* const holderp,
                                     AstVar* const stdrandp) {
        FileLine* const fl = holderp->fileline();
        AstVar* const sizeOkVarp = new AstVar{fl, VVarType::BLOCKTEMP, "__Vsize_ok",
                                              randomizeFuncp->findBasicDType(VBasicDTypeKwd::BIT)};
        sizeOkVarp->funcLocal(true);
        randomizeFuncp->addDeclsp(sizeOkVarp);
        randomizeFuncp->addStmtsp(new AstAssign{fl, new AstVarRef{fl, sizeOkVarp, VAccess::WRITE},
                                                newStdSolverCallp(stdrandp)});
        AstNodeStmt* resizesp = nullptr;
        for (AstVar* const arrVarp : arrays) {
            AstCMethodHard* const resizep = new AstCMethodHard{
                fl, new AstVarRef{fl, arrVarp, VAccess::WRITE}, VCMethod::DYN_RESIZE,
                new AstVarRef{fl, VN_AS(arrVarp->user4p(), Var), VAccess::READ}};
            resizep->dtypeSetVoid();
            resizesp = AstNode::addNext(resizesp, resizep->makeStmt());
        }
        randomizeFuncp->addStmtsp(
            new AstIf{fl, new AstVarRef{fl, sizeOkVarp, VAccess::READ}, resizesp});
        randomizeFuncp->addStmtsp(implementConstraintsClearAll(fl, stdrandp));
        for (AstVar* const arrVarp : arrays) {
            // The solver gives every element a value, not only the constrained ones
            AstCMethodHard* const writep
                = new AstCMethodHard{fl, new AstVarRef{fl, stdrandp, VAccess::READWRITE},
                                     VCMethod::RANDOMIZER_WRITE_VAR};
            writep->dtypeSetVoid();
            writep->addPinsp(new AstVarRef{fl, arrVarp, VAccess::WRITE});
            writep->addPinsp(new AstConst{
                fl, AstConst::Unsized64{},
                static_cast<uint64_t>(SmtUtil::arrayElementDTypep(arrVarp->dtypep())->width())});
            AstCExpr* const namep
                = new AstCExpr{fl, AstCExpr::Pure{}, "\"" + arrVarp->name() + "\""};
            namep->dtypeSetUInt32();
            writep->addPinsp(namep);
            writep->addPinsp(
                new AstConst{fl, AstConst::Unsized64{},
                             static_cast<uint64_t>(arrVarp->dtypep()->dimensions(false).second)});
            randomizeFuncp->addStmtsp(SmtUtil::makeRegistrationStmts(writep));
        }
        addStdRandomizeSetup(randomizeFuncp, holderp, stdrandp);
        for (AstVar* const arrVarp : arrays) {
            randomizeFuncp->addStmtsp(newPinSizeVariable(fl, arrVarp, stdrandp));
        }
        return sizeOkVarp;
    }
    static AstCExpr* newStdSolverCallp(AstVar* const stdrandp) {
        FileLine* const fl = stdrandp->fileline();
        AstCExpr* const callp = new AstCExpr{fl};
        callp->dtypeSetBit();
        callp->add(new AstVarRef{fl, stdrandp, VAccess::READWRITE});
        callp->add(".next()");
        return callp;
    }
    AstNodeExpr* lowerStdRandomizeWith(AstNodeFTaskRef* nodep, AstFunc* randomizeFuncp,
                                       AstNode* capturedTreep, AstVar* stdrandp) override {
        FileLine* const fl = nodep->fileline();
        // Clear old constraints and variables for std::randomize with clause
        randomizeFuncp->addStmtsp(
            implementConstraintsClearAll(randomizeFuncp->fileline(), stdrandp));
        const std::vector<AstVar*> arrays
            = replaceStdRandomizeSizes(randomizeFuncp, capturedTreep);
        AstBegin* const holderp = SmtUtil::newItemsHolderp(fl, capturedTreep);
        lowerDistConstraints(randomizeFuncp, VN_AS(holderp->declsp(), NodeConstraintItem),
                             nullptr);
        // Lowered again once the arrays are resized
        AstBegin* const elementsHolderp = arrays.empty() ? nullptr : holderp->cloneTree(false);
        addStdRandomizeSetup(randomizeFuncp, holderp, stdrandp);
        if (arrays.empty()) return newStdSolverCallp(stdrandp);
        AstVar* const sizeOkVarp
            = addStdRandomizeSizeSolve(randomizeFuncp, arrays, elementsHolderp, stdrandp);
        return new AstAnd{fl, new AstVarRef{fl, sizeOkVarp, VAccess::READ},
                          newStdSolverCallp(stdrandp)};
    }
    AstNodeExpr* lowerCheckOnly(AstClass* classp, AstFunc* funcp) override {
        FileLine* const fl = classp->fileline();
        AstVar* const classGenp = SmtUtil::getRandomGenerator(classp);
        if (!classGenp) return new AstConst{fl, AstConst::WidthedValue{}, 32, 1};
        AstNodeModule* const genModp = VN_AS(classGenp->user2p(), NodeModule);
        funcp->addStmtsp(implementConstraintsClear(fl, classGenp));
        AstTask* const setupAllTaskp = SmtUtil::getCreateConstraintSetupFunc(classp, m_memberMap);
        funcp->addStmtsp((new AstTaskRef{fl, setupAllTaskp})->makeStmt());
        AstCExpr* const solverCallp = new AstCExpr{fl};
        solverCallp->dtypeSetBit();
        solverCallp->add(new AstVarRef{fl, genModp, classGenp, VAccess::READWRITE});
        solverCallp->add(".next_check_only(__Vm_rng)");
        classp->needRNG(true);
        return solverCallp;
    }
};

//######################################################################
// V3SolverSmt class functions

std::unique_ptr<V3SolverLowering> V3SolverSmt::newLowering(VMemberMap& memberMap,
                                                           V3UniqueNames& uniqueNames,
                                                           const RandModeVars& modeVars,
                                                           VNDeleter& deleter) const {
    return std::unique_ptr<V3SolverLowering>{
        new SolverSmtLowering{memberMap, uniqueNames, modeVars, deleter}};
}

std::vector<std::string> V3SolverSmt::runtimeCFlags() const {
    std::vector<std::string> cflags;
    const std::string solver = V3Options::getenvVERILATOR_SOLVER();
    if (solver != "") {
        cflags.emplace_back("-DVM_SOLVER_DEFAULT='\"" + V3OutFormatter::quoteNameControls(solver)
                            + "\"'");
    }
    const std::string sampler = V3Options::getenvVERILATOR_RAND_SAMPLER();
    if (sampler != "") {
        cflags.emplace_back("-DVM_RAND_SAMPLER_DEFAULT='\""
                            + V3OutFormatter::quoteNameControls(sampler) + "\"'");
    }
    return cflags;
}

std::string V3SolverSmt::enumRange(AstNodeDType* dtypep) const {
    return SmtUtil::enumRange(dtypep);
}
