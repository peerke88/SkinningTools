#ifndef RELAX_GRAD_DESCENT_OPTIM_HPP
#define RELAX_GRAD_DESCENT_OPTIM_HPP
#include <vector>
#include <map>
#include "data/weight_constraints.hpp"
namespace tbx_maya { class Sub_mesh; }
namespace skin_brush {
class Node_swe_cache;
class Rig;
// Reference poses and matrix blocks are cached per runtime reference; the
// working layout/rotations/gradients belong only to the current brush region.
void relax_grad_descent_optim(
        Node_swe_cache* cache,
        std::vector<std::map<int,float>>& weights,
        const Rig& rig,
        const weight_constraints::Ranges& ranges,
        const std::vector<bool>& locks,
        const weight_constraints::FrozenRows& source_rows,
        bool extra_links,
        const tbx_maya::Sub_mesh& sub_mesh,
        int max_iterations=61);
}
#endif
