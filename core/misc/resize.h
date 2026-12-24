#ifndef BEAMEDGE_RESIZE_H
#define BEAMEDGE_RESIZE_H

#include <cstddef>
#include <vector>
#include <Eigen/Core>

namespace beamedge
{
    /** @brief Resize a std::vector only when its size differs. */
    template <typename T, typename Alloc>
    inline void ResizeIfNeeded(std::vector<T, Alloc> &container, std::size_t size)
    {
        if (container.size() != size)
            container.resize(size);
    }

    /** @brief Resize an Eigen matrix/vector only when its dimensions differ. */
    template <typename Derived>
    inline void ResizeIfNeeded(Eigen::MatrixBase<Derived> &matrix, Eigen::Index rows, Eigen::Index cols)
    {
        if (matrix.rows() != rows || matrix.cols() != cols)
            matrix.resize(rows, cols);
    }
}

#endif
