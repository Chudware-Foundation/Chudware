// The mesh faces two bodies touch with: where a line meets them, and how a point there moves with
// the nodes. fea_contact.cpp puts its springs at points inside these faces.
#pragma once

#include <array>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

#include <Eigen/Dense>

namespace chudware::sim {

struct ContactFace {
    std::array<int, 6> nodes{};  // corners in order round the face, then the mid-edge nodes
    int count = 0;               // 3 and 6: triangle, 4: quad
    int body = 0;                // mesh component
    Eigen::Vector3d outward{0.0, 0.0, 0.0};  // unit, of the flat face through the corners
    double size = 0.0;           // mean edge length, mm
    double sag = 0.0;            // how far a flat face can lie off the round surface it stands for, mm
    bool rim = false;            // it borders a sharp edge of its body
};

class ContactFaces {
public:
    // `reach`: how far apart two surfaces may be, mm. The faces may be apart by their sag on top.
    ContactFaces(const std::vector<double>& points, std::vector<ContactFace> faces, double reach);

    // A point inside a face. Values given at the nodes are carried there by `weights`.
    struct Point {
        Eigen::Vector3d at;
        double area = 0.0;  // the part of the face it stands for, mm^2
        std::array<double, 6> weights{};
    };
    // Enough of them to add up any push that varies over the face like the movement does. On a rim
    // they reach the edge, because that is what holds a part that is about to tip.
    std::vector<Point> points_of(const ContactFace& face) const;

    struct Hit {
        const ContactFace* face = nullptr;
        double gap = 0.0;  // from the point to the face along the line, mm
        Eigen::Vector3d at;
        std::array<double, 6> weights{};
    };
    // The nearest face of every other body that the line through `from`, a point of `own`, along
    // `line` meets within reach, and that faces back: outward . line <= -opposition.
    std::vector<Hit> across(const Eigen::Vector3d& from, const Eigen::Vector3d& line, const ContactFace& own,
                            double opposition) const;

    // A piece where two faces of different bodies lie over each other, inside one face of either.
    struct Shared {
        const ContactFace* low = nullptr;   // on the body with the lower number
        const ContactFace* high = nullptr;
        Eigen::Vector3d normal;  // unit, from low to high
        struct Point {
            Eigen::Vector3d at;  // halfway between the two faces
            double gap = 0.0;    // from low to high along the normal, mm
            double area = 0.0;   // the part of the piece it stands for, mm^2
            std::array<double, 6> low_weights{}, high_weights{};
            // How fast the weights grow along the face, square to the normal, 1/mm.
            std::array<Eigen::Vector3d, 6> low_slopes, high_slopes;
        };
        std::vector<Point> points;
    };
    // Every such piece whose faces lie within reach and face each other. Its points add up any product
    // of two movements over the piece exactly, so an even pull stays even whatever the two meshes are.
    void shared(double opposition, const std::function<void(const Shared&)>& visit) const;

    const std::vector<ContactFace>& faces() const { return faces_; }

private:
    // Where the line meets the face or its continuation.
    bool meet(const ContactFace& face, const Eigen::Vector3d& from, const Eigen::Vector3d& line, double& u,
              double& v, Hit& hit) const;
    Eigen::Vector3d node(int id) const {
        return Eigen::Vector3d::Map(&points_[static_cast<std::size_t>(id) * 3]);
    }

    const std::vector<double>& points_;
    std::vector<ContactFace> faces_;
    double reach_;
    // Faces by place, one grid for each size of face: every face lies in 8 cells or fewer, and a
    // cell holds only faces about as large as itself.
    std::map<double, std::unordered_map<long long, std::vector<int>>> grids_;  // by cell size, mm
};

}  // namespace chudware::sim
