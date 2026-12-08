#ifndef SMOOTHING_HPP
#define SMOOTHING_HPP

#include <vector>
#include <map>
#include <toolbox_maths/vector2.hpp>

namespace tbx_maya { class Sub_mesh; }
namespace skin_brush {
    struct Joint_scopes;
    class Rig;
    namespace sparse_smoothing { struct Workspace; }

    enum Smoothing_type {
        /// Uniform weights: does not account for irregular mesh geometry.
        eUNIFORM = 0,
        /// Inverse-distance weights.
        eEDGE_LENGTH,
        /// Cotangent weights preserve mesh detail.
        eCOTAN,
        /// Cotangent weights with inverse-distance weights at extra links.
        eMIXED_LINK
    };

    // The optional workspace belongs to the runtime reference cache. Direct
    // callers without a workspace use an invocation-local scratch/cache.
    void smooth_skin_weights_all_joints(std::vector<std::map<int, float> >& weights,
                                        const Rig& rig,
                                        const std::vector<tbx::Vec2>& constraints,
                                        int max_influences,
                                        const std::vector<bool>& locked_joints,
                                        const tbx_maya::Sub_mesh& sub_mesh,
                                        Smoothing_type type = eCOTAN,
                                        sparse_smoothing::Workspace* workspace = nullptr);
}
#endif // SMOOTHING_HPP
