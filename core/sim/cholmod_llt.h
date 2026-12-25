#pragma once
// CHOLMOD's supernodal Cholesky with its failures reported and no size limit.
//
// Eigen's wrapper reports Success after an analysis CHOLMOD refused, and the numeric step
// then reads the factor that was never made. With 32-bit indices CHOLMOD refuses any factor
// past 2^31 entries, about 1.4 million unknowns in a solid part, so a large study took the
// whole process down. CholmodLLT checks CHOLMOD's own status after every step and repeats an
// analysis that was too large with 64-bit indices.
#ifdef CHUDWARE_WITH_CHOLMOD

// Eigen includes cholmod.h inside extern "C", and cholmod.h includes omp.h, which has C++ templates.
// So omp.h has to come first. Eigen itself includes it only when it threads its own products.
#ifdef _OPENMP
#include <omp.h>
#endif
#include <Eigen/CholmodSupport>
#include <Eigen/SparseCore>

#include <algorithm>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>

namespace chudware::sim {

template <class Index>
class CholmodFactor
    : public Eigen::CholmodSupernodalLLT<Eigen::SparseMatrix<double, Eigen::ColMajor, Index>> {
public:
    using Matrix = Eigen::SparseMatrix<double, Eigen::ColMajor, Index>;
    using Base = Eigen::CholmodSupernodalLLT<Matrix>;

    ~CholmodFactor() {
        if constexpr (kNarrow) {
            cholmod_free_dense(&solution_, &context());
            cholmod_free_dense(&work_y_, &context());
            cholmod_free_dense(&work_e_, &context());
        } else {
            cholmod_l_free_dense(&solution_, &context());
            cholmod_l_free_dense(&work_y_, &context());
            cholmod_l_free_dense(&work_e_, &context());
        }
    }

    void analyzePattern(const Matrix& A) {
        Base::analyzePattern(A);
        check();
    }
    void factorize(const Matrix& A) {
        if (!this->m_cholmodFactor) {
            this->m_info = Eigen::NumericalIssue;
            return;
        }
        Base::factorize(A);
        check();
    }
    int status() const { return context().status; }

    // L y = P b and x = Pᵀ L⁻ᵀ y, the two halves of a solve.
    void lower_solve(const double* in, double* out) const {
        const auto* p = static_cast<const Index*>(this->m_cholmodFactor->Perm);
        Eigen::VectorXd permuted(this->rows());
        for (Eigen::Index i = 0; i < this->rows(); ++i) permuted[i] = in[p[i]];
        half_solve(CHOLMOD_L, permuted.data());
        std::copy_n(static_cast<const double*>(solution_->x), this->rows(), out);
    }
    void upper_solve(const double* in, double* out) const {
        half_solve(CHOLMOD_Lt, in);
        const auto* p = static_cast<const Index*>(this->m_cholmodFactor->Perm);
        const auto* x = static_cast<const double*>(solution_->x);
        for (Eigen::Index i = 0; i < this->rows(); ++i) out[p[i]] = x[i];
    }

private:
    static constexpr bool kNarrow = std::is_same_v<Index, int>;

    cholmod_common& context() const { return const_cast<CholmodFactor*>(this)->cholmod(); }
    void check() {
        if (status() < CHOLMOD_OK) this->m_info = Eigen::NumericalIssue;
    }
    void half_solve(int system, const double* input) const {
        cholmod_dense rhs{};
        rhs.nrow = rhs.nzmax = rhs.d = static_cast<size_t>(this->rows());
        rhs.ncol = 1;
        rhs.x = const_cast<double*>(input);
        rhs.xtype = CHOLMOD_REAL;
        rhs.dtype = CHOLMOD_DOUBLE;
        const auto solve = [&] {
            if constexpr (kNarrow) return &cholmod_solve2;
            else return &cholmod_l_solve2;
        }();
        if (!solve(system, this->m_cholmodFactor, &rhs, nullptr, &solution_, nullptr, &work_y_,
                   &work_e_, &context()) || !solution_)
            throw std::runtime_error("CHOLMOD triangular solve failed");
    }
    mutable cholmod_dense* solution_ = nullptr;
    mutable cholmod_dense* work_y_ = nullptr;
    mutable cholmod_dense* work_e_ = nullptr;
};

// Says nothing about whether the matrix is positive definite, so it must not reach the
// callers' fallbacks for a singular model.
struct FactorOutOfMemory : std::bad_alloc {
    const char* what() const noexcept override {
        return "the stiffness factorization ran out of memory; use a larger mesh_size_mm";
    }
};

class CholmodLLT {
public:
    using Matrix = Eigen::SparseMatrix<double>;

    cholmod_common& cholmod() { return wide_ ? wide_->cholmod() : narrow_->cholmod(); }

    void analyzePattern(const Matrix& A) {
        wide_.reset();
        if (!narrow_) narrow_ = std::make_unique<CholmodFactor<int>>();
        narrow_->analyzePattern(A);
        if (narrow_->status() != CHOLMOD_TOO_LARGE) return check_memory();
        wide_ = std::make_unique<CholmodFactor<SuiteSparse_long>>();
        const cholmod_common& chosen = narrow_->cholmod();
        wide_->cholmod().nmethods = chosen.nmethods;
        wide_->cholmod().method[0].ordering = chosen.method[0].ordering;
        wide_->cholmod().postorder = chosen.postorder;
        narrow_.reset();
        wide_->analyzePattern(A);
        check_memory();
    }
    void factorize(const Matrix& A) {
        if (wide_) wide_->factorize(A);
        else narrow_->factorize(A);
        check_memory();
    }
    void compute(const Matrix& A) {
        analyzePattern(A);
        factorize(A);
    }
    Eigen::ComputationInfo info() const { return wide_ ? wide_->info() : narrow_->info(); }
    bool uses_wide_indices() const { return wide_ != nullptr; }

    template <class Rhs>
    typename Rhs::PlainObject solve(const Eigen::MatrixBase<Rhs>& b) const {
        if (wide_) return wide_->solve(b);
        return narrow_->solve(b);
    }
    void lower_solve(const double* in, double* out) const {
        if (wide_) wide_->lower_solve(in, out);
        else narrow_->lower_solve(in, out);
    }
    void upper_solve(const double* in, double* out) const {
        if (wide_) wide_->upper_solve(in, out);
        else narrow_->upper_solve(in, out);
    }

private:
    void check_memory() const {
        const int status = wide_ ? wide_->status() : narrow_->status();
        if (status == CHOLMOD_OUT_OF_MEMORY || status == CHOLMOD_TOO_LARGE)
            throw FactorOutOfMemory();
    }
    std::unique_ptr<CholmodFactor<int>> narrow_ = std::make_unique<CholmodFactor<int>>();
    std::unique_ptr<CholmodFactor<SuiteSparse_long>> wide_;
};

}  // namespace chudware::sim

#endif
