#pragma once
// Phase 06: standalone local ARAP primitives. No Maya calls or global mesh
// allocation. Reference geometry/pose lifetime is owned by the brush cache.
#include <Eigen/Dense>
#include <Eigen/SVD>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
#include "data/weight_constraints.hpp"
#include "data/brush_region.hpp"
#include "sbr_profile.hpp"
#include "sbr_parallel.hpp"

namespace skin_brush { namespace relax_local {
using Row = std::map<int,float>;
using Weights = std::vector<Row>;
using Vec = Eigen::Vector3f;
using DVec = Eigen::Vector3d;
using Rotation = Eigen::Matrix3f;

struct Neighbor {
    int vertex;
    double coefficient;
    std::vector<int> influences;
    bool operator==(const Neighbor& o) const {
        return vertex == o.vertex && coefficient == o.coefficient && influences == o.influences;
    }
};
struct Signature {
    std::vector<int> influences;
    std::vector<Neighbor> neighbors;
    double sum = 0.0;
    bool operator==(const Signature& o) const {
        return sum == o.sum && influences == o.influences && neighbors == o.neighbors;
    }
    std::size_t bytes() const {
        std::size_t n = sizeof(Signature) + influences.capacity()*sizeof(int)
            + neighbors.capacity()*sizeof(Neighbor);
        for (const auto& e : neighbors) n += e.influences.capacity()*sizeof(int);
        return n;
    }
};
inline std::vector<int> support(const Row& row) {
    std::vector<int> out; out.reserve(row.size());
    for (const auto& p : row) out.push_back(p.first);
    return out;
}
// Contiguous coefficients in original row / neighbor / column order. Keep
// separate block dot products to preserve the Phase 04 gradient arithmetic.
struct MatrixRow {
    Signature signature;
    std::size_t stride = 0;
    std::vector<double> coefficients;
    explicit MatrixRow(Signature key) : signature(std::move(key)) {
        stride = signature.influences.size();
        for (const auto& e : signature.neighbors) stride += e.influences.size();
        if (stride && signature.influences.size() > coefficients.max_size()/stride)
            throw std::length_error("SBR: Relax matrix row too large");
        coefficients.resize(signature.influences.size()*stride, 0.0);
    }
    std::size_t bytes() const {
        return sizeof(MatrixRow) - sizeof(Signature) + signature.bytes()
            + coefficients.capacity()*sizeof(double);
    }
    // Gradients and skin positions intentionally separate: the original
    // gradient_deformer uses double transforms, skin_matrix uses float.
    template<class NeighborSamples>
    void accumulate(const std::vector<DVec>& gradient, const std::vector<DVec>& skin,
                    const NeighborSamples& neighbor_samples) {
        const auto n = signature.influences.size();
        for (std::size_t i=0; i<n; ++i) {
            std::size_t k=i*stride;
            for (std::size_t j=0; j<n; ++j)
                coefficients[k++] += gradient[i].dot(skin[j]) * (4.0*signature.sum);
            for (std::size_t e=0; e<signature.neighbors.size(); ++e) {
                const auto& samples = neighbor_samples(e);
                for (const auto& p : samples)
                    coefficients[k++] += gradient[i].dot(p) * signature.neighbors[e].coefficient * 4.0;
            }
        }
    }
    template<class NeighborValues>
    void evaluate(const std::vector<float>& own, const NeighborValues& neighbor_values,
                  const std::vector<double>& b, std::vector<float>& out) const {
        out.resize(own.size());
        for (std::size_t i=0; i<own.size(); ++i) {
            std::size_t k=i*stride;
            double val=0.0;
            for (float x : own) val += coefficients[k++]*x;
            for (std::size_t e=0; e<signature.neighbors.size(); ++e) {
                double sub=0.0;
                for (float x : neighbor_values(e)) sub += coefficients[k++]*x;
                val -= sub;
            }
            out[i]=static_cast<float>(val-b[i]);
        }
    }
};
// A byte- and row-bounded LRU. Shared leases keep the active stroke valid even
// if a later insertion evicts its matrix. No stale references after eviction.
class MatrixCache {
    using Ptr = std::shared_ptr<MatrixRow>;
    struct Entry { Ptr row; std::list<int>::iterator order; std::size_t bytes; };
    std::unordered_map<int,Entry> _rows;
    std::list<int> _lru;
    std::size_t _bytes=0, _limit, _row_limit;
    void erase(std::unordered_map<int,Entry>::iterator it) {
        _bytes -= it->second.bytes; _lru.erase(it->second.order); _rows.erase(it);
    }
public:
    explicit MatrixCache(std::size_t bytes=64u*1024u*1024u, std::size_t rows=32768)
        : _limit(bytes), _row_limit(rows) {}
    MatrixCache(const MatrixCache&)=delete;
    MatrixCache& operator=(const MatrixCache&)=delete;
    std::size_t size() const { return _rows.size(); }
    std::size_t bytes() const { return _bytes; } // payload estimate, excludes allocator overhead
    Ptr find(int vertex, const Signature& key, bool* invalidated=nullptr) {
        if (invalidated) *invalidated=false;
        auto it=_rows.find(vertex);
        if (it==_rows.end()) return {};
        if (!(it->second.row->signature==key)) { if (invalidated) *invalidated=true; erase(it); return {}; }
        _lru.splice(_lru.begin(), _lru, it->second.order);
        return it->second.row;
    }
    void retain(int vertex, const Ptr& row) {
        const auto n=row->bytes();
        if (!_row_limit || n>_limit) return;
        auto it=_rows.find(vertex); if (it!=_rows.end()) erase(it);
        while (!_lru.empty() && (_rows.size()>=_row_limit || _bytes>_limit-n)) erase(_rows.find(_lru.back()));
        _lru.push_front(vertex);
        try { _rows.emplace(vertex, Entry{row,_lru.begin(),n}); }
        catch (...) { _lru.pop_front(); throw; }
        _bytes+=n;
    }
};
inline Rotation covariance_rotation(const Rotation& covariance) {
    if (!covariance.allFinite()) throw std::runtime_error("SBR: invalid ARAP covariance");
    Eigen::JacobiSVD<Rotation> svd(covariance,Eigen::ComputeFullU|Eigen::ComputeFullV);
    const Rotation V=svd.matrixV(), Ut=svd.matrixU().transpose();
    Rotation eye=Rotation::Identity();
    // Retain original determinant correction, not a changed reflection policy.
    eye(2,2)=(V*Ut).determinant();
    return V*eye*Ut;
}
struct Edge {
    std::size_t neighbor;
    float coefficient;
    Vec rest; // exact unweighted reference edge for b
    Vec weighted_rest; // original float multiply for covariance
};
struct Vertex {
    int id;
    Row row;
    std::vector<float> values;
    std::vector<Edge> edges;
};
struct WorkRow {
    std::shared_ptr<MatrixRow> matrix;
    bool build=false;
    std::vector<double> b;
    Row previous;
    std::vector<float> gradient, next_gradient;
};
struct Stats {
    std::size_t hits=0, misses=0, invalidations=0, coefficients=0, evaluations=0,
        legacy_evaluations=0, rotations=0, samples=0;
};
// Vertex order: targets, first halo, second halo. Every target/rotation edge
// points into the exact local dependency set, even for directed Volume links.
class Workspace {
public:
    std::vector<Vertex> vertices;
    std::vector<WorkRow> work;
    std::size_t targets=0, rotation_vertices=0;
    Stats stats;
private:
    std::vector<Vec> _positions;
    std::vector<Rotation> _rotations;
    std::vector<std::vector<DVec>> _gradients, _skins;
    std::vector<unsigned char> _need_skin;
    std::array<std::vector<float>,parallel::max_lanes> _raw;
    std::vector<float> _serial_projected;
    // Reuse integer per-lane counters; floating point reductions are ordered
    // on the caller to preserve convergence and BB step size exactly.
    std::size_t _legacy_evaluations_per_pose=0, _samples_per_pose=0;
public:
    template<class Neighbors,class Coeff,class Rest,class Sum>
    void prepare(const Weights& weights, const std::vector<int>& selected,
                 const Neighbors& neighbors, const Coeff& coeff, const Rest& rest,
                 const Sum& sum, float prune, MatrixCache& cache) {
        stats=Stats(); vertices.clear(); work.clear();
        _legacy_evaluations_per_pose=0; _samples_per_pose=0;
        auto ids=region::unique(selected,weights.size());
        targets=ids.size();
        ids=region::expand(ids,weights.size(),1,neighbors);
        rotation_vertices=ids.size();
        ids=region::expand(ids,weights.size(),1,neighbors);
        std::unordered_map<int,std::size_t> local; local.reserve(ids.size());
        vertices.reserve(ids.size());
        for (int id : ids) {
            local.emplace(id,vertices.size());
            Vertex v; v.id=id;
            // Canonical current support: don't resurrect historical zero columns.
            for (const auto& p : weights.at(id)) if (!(p.second < prune)) v.row.emplace(p);
            vertices.push_back(std::move(v));
        }
        for (std::size_t i=0;i<rotation_vertices;++i) {
            auto& v=vertices[i]; std::size_t edge=0;
            for (int n : neighbors(v.id)) {
                const float w=coeff(v.id,edge);
                const Vec r=rest(v.id,n,edge++);
                v.edges.push_back(Edge{local.at(n),w,r,r*w});
                _legacy_evaluations_per_pose+=2;
            }
        }
        work.resize(targets);
        _need_skin.assign(rotation_vertices,0);
        _positions.resize(vertices.size());
        _rotations.resize(rotation_vertices);
        _gradients.resize(targets);
        _skins.resize(rotation_vertices);
        for (std::size_t i=0;i<targets;++i) {
            auto& v=vertices[i]; auto& w=work[i];
            std::size_t nonzero=0; for (const auto& p : v.row) if (p.second>prune) ++nonzero;
            if (nonzero<2) continue;
            Signature key; key.influences=support(v.row); key.sum=sum(v.id);
            for (const auto& e : v.edges) {
                const auto& neighbor=vertices[e.neighbor];
                key.neighbors.push_back(Neighbor{neighbor.id,e.coefficient,support(neighbor.row)});
            }
            bool invalidated=false;
            w.matrix=cache.find(v.id,key,&invalidated);
            if (invalidated) ++stats.invalidations;
            if (w.matrix) ++stats.hits;
            else { w.matrix=std::make_shared<MatrixRow>(std::move(key)); w.build=true;
                   ++stats.misses; stats.coefficients+=w.matrix->coefficients.size();
                   _need_skin[i]=1;
                   for (const auto& e:v.edges) _need_skin[e.neighbor]=1; }
            w.b.resize(v.row.size(),0.0); w.gradient.resize(v.row.size(),0.0f);
            _samples_per_pose+=v.row.size();
        }
        for (std::size_t i=0;i<rotation_vertices;++i) {
            auto& v=vertices[i]; v.values.reserve(v.row.size());
            if (_need_skin[i]) _samples_per_pose+=v.row.size();
            for (const auto& p:v.row) v.values.push_back(p.second);
        }
    }
    // Pose provider: deformation(vert,weights), gradient(vert,influence),
    // skin(vert,influence). These are read-only native functions.
    template<class Deform,class Gradient,class Skin>
    void add_pose(const Deform& deform,const Gradient& gradient,const Skin& skin) {
        // Every stage has a barrier. Pose order and per-row accumulation
        // order stay unchanged, and no worker touches the cache or profiler.
        {
            profile::Stage stage("relax.deform_positions");
            parallel::for_rows(vertices.size(),parallel::pose_sample_grain,[&](unsigned,std::size_t i) {
                const auto& v=vertices[i]; _positions[i]=deform(v.id,v.row);
            });
            stats.evaluations+=vertices.size();
        }
        {
            profile::Stage stage("relax.svd_rotations");
            const unsigned lanes=parallel::lanes_for(rotation_vertices,parallel::svd_grain);
            profile::maximum("relax_svd_threads",lanes);
            parallel::run_chunks(rotation_vertices,lanes,[&](unsigned,std::size_t first,std::size_t last) {
                for (std::size_t i=first;i<last;++i) {
                    Rotation cov=Rotation::Zero();
                    for (const auto& e:vertices[i].edges) {
                        const Vec q=_positions[i]-_positions[e.neighbor];
                        cov.noalias() += e.weighted_rest*q.transpose();
                    }
                    _rotations[i]=covariance_rotation(cov);
                }
            });
            stats.legacy_evaluations+=_legacy_evaluations_per_pose;
            stats.rotations+=rotation_vertices;
        }
        {
            profile::Stage stage("relax.influence_samples");
            parallel::for_rows(rotation_vertices,parallel::pose_sample_grain,[&](unsigned,std::size_t i) {
                const auto& v=vertices[i];
                if (i<targets && work[i].matrix) {
                    auto& out=_gradients[i]; out.clear(); out.reserve(v.row.size());
                    for (const auto& p:v.row) out.push_back(gradient(v.id,p.first));
                }
                if (_need_skin[i]) {
                    auto& out=_skins[i]; out.clear(); out.reserve(v.row.size());
                    for (const auto& p:v.row) out.push_back(skin(v.id,p.first));
                }
            });
            stats.samples+=_samples_per_pose;
        }
        {
            profile::Stage stage("relax.gradient_b");
            parallel::for_rows(targets,parallel::matrix_grain,[&](unsigned,std::size_t i) {
                auto& w=work[i]; if (!w.matrix) return;
                const auto& v=vertices[i]; const Eigen::Matrix3d Ri=_rotations[i].cast<double>();
                DVec b=DVec::Zero();
                for (const auto& e:v.edges) {
                    const Eigen::Matrix3d Rj=_rotations[e.neighbor].cast<double>();
                    b += (2.0*e.coefficient)*(Ri+Rj)*e.rest.cast<double>();
                }
                for (std::size_t k=0;k<v.row.size();++k) w.b[k]+=_gradients[i][k].dot(b);
            });
        }
        if (stats.misses) {
            profile::Stage stage("relax.matrix_build");
            parallel::for_rows(targets,parallel::matrix_grain,[&](unsigned,std::size_t i) {
                if (!work[i].build) return;
                const auto& v=vertices[i];
                work[i].matrix->accumulate(_gradients[i],_skins[i],[&](std::size_t e)->const std::vector<DVec>& {
                    return _skins[v.edges[e].neighbor];
                });
            });
        }
    }
    void retain(MatrixCache& cache,bool enabled) {
        // Do not displace the interactive working set during a large flood.
        if (enabled) for (std::size_t i=0;i<targets;++i) if (work[i].build) cache.retain(vertices[i].id,work[i].matrix);
    }
    // Jacobi gradient read: all targets see the same pre-step weights.
    // Reuse contiguous numeric views rather than traversing map nodes for every dot.
    void refresh_values() {
        for (std::size_t i=0;i<targets;++i) {
            auto& v=vertices[i];
            v.values.clear(); v.values.reserve(v.row.size());
            for (const auto& p : v.row) v.values.push_back(p.second);
        }
    }
    float step(const weight_constraints::FrozenRows& frozen,bool bb,bool track_previous,
               std::size_t& rejected,bool& fallback) {
        refresh_values();
        double energy=0.0,numerator=0.0,denominator=0.0; float max_norm=0.0f;
        const unsigned lanes=parallel::lanes_for(targets,parallel::gradient_grain);
        profile::maximum("relax_gradient_threads",lanes);
        std::array<std::size_t,parallel::max_lanes> failures{};
        auto evaluate=[&](std::size_t i,std::vector<float>& raw,std::vector<float>& projected) {
            auto& w=work[i]; const auto& v=vertices[i];
            w.matrix->evaluate(v.values,[&](std::size_t e)->const std::vector<float>& {
                return vertices[v.edges[e].neighbor].values;
            },w.b,raw);
            return weight_constraints::project_gradient(v.row,weight_constraints::frozen_at(frozen,v.id),raw,projected);
        };
        // Exact ordered reduction, not a per-thread sum. Thread counts cannot
        // change the floating point summation order or convergence decision.
        auto reduce=[&](std::size_t i,const std::vector<float>& projected) {
            auto& w=work[i]; const auto& v=vertices[i];
            std::size_t k=0;
            for (const auto& p:v.row) {
                const float g=projected[k];
                if (bb) {
                    const double diff=double(g)-w.gradient[k];
                    const auto prev=w.previous.find(p.first);
                    const double dx=prev==w.previous.end()?0.0:double(p.second)-prev->second;
                    numerator+=dx*diff; denominator+=diff*diff;
                }
                w.gradient[k++]=g; energy+=double(g)*g; max_norm=std::max(max_norm,std::abs(g));
            }
        };
        if (lanes==1) {
            // Small strokes retain Phase 06's fused serial evaluate/reduce loop.
            parallel::report(1);
            for (std::size_t i=0;i<targets;++i) if (work[i].matrix) {
                if (!evaluate(i,_raw[0],_serial_projected)) ++rejected;
                reduce(i,_serial_projected);
            }
        } else if (lanes>1) {
            parallel::run_chunks(targets,lanes,[&](unsigned lane,std::size_t first,std::size_t last) {
                auto& raw=_raw[lane]; std::size_t count=0;
                for (std::size_t i=first;i<last;++i) if (work[i].matrix)
                    if (!evaluate(i,raw,work[i].next_gradient)) ++count;
                failures[lane]=count;
            });
            for (unsigned lane=0;lane<lanes;++lane) rejected+=failures[lane];
            for (std::size_t i=0;i<targets;++i) if (work[i].matrix) reduce(i,work[i].next_gradient);
        }
        const float norm=targets?static_cast<float>(energy/targets):0.0f;
        if (!(max_norm>0.0f) || !std::isfinite(max_norm)) return norm;
        double step_size=0.0005/max_norm;
        if (bb) {
            const double s=denominator>0?numerator/denominator:0.0;
            if (std::isfinite(s)&&s>0&&s<=std::numeric_limits<float>::max()) step_size=static_cast<float>(s);
            else { step_size=0.0005f/max_norm; fallback=true; }
        }
        parallel::run_chunks(targets,lanes,[&](unsigned lane,std::size_t first,std::size_t last) {
            std::size_t count=0;
            for (std::size_t i=first;i<last;++i) {
                auto& w=work[i]; auto& v=vertices[i]; if (!w.matrix) continue;
                if (!weight_constraints::step_layout(v.row,weight_constraints::frozen_at(frozen,v.id),w.gradient.data(),step_size,
                        track_previous?&w.previous:nullptr)) ++count;
            }
            failures[lane]=count;
        });
        for (unsigned lane=0;lane<lanes;++lane) rejected+=failures[lane];
        return norm;
    }
    void write(Weights& weights) const {
        for (std::size_t i=0;i<targets;++i) weights.at(vertices[i].id)=vertices[i].row;
    }
};
}} // namespace skin_brush::relax_local
