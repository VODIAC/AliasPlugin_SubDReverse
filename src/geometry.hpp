#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace rev {

struct Vec3 {
    double x = 0, y = 0, z = 0;
    double operator[](std::size_t i) const { return i == 0 ? x : i == 1 ? y : z; }
    double& operator[](std::size_t i) { return i == 0 ? x : i == 1 ? y : z; }
};
struct Vec4 {
    double x = 0, y = 0, z = 0, w = 1;
    double operator[](std::size_t i) const { return i == 3 ? w : i == 0 ? x : i == 1 ? y : z; }
    bool operator==(const Vec4& p) const { return x == p.x && y == p.y && z == p.z && w == p.w; }
    bool operator<(const Vec4& p) const;
};

Vec3& operator+=(Vec3& a, Vec3 b);
Vec3& operator-=(Vec3& a, Vec3 b);
Vec3 operator+(Vec3 a, Vec3 b);
Vec3 operator-(Vec3 a, Vec3 b);
Vec3 operator*(Vec3 a, double scale);
Vec3 operator*(double scale, Vec3 a);
Vec3 operator/(Vec3 a, double scale);
double dot(Vec3 a, Vec3 b);
Vec3 cross(Vec3 a, Vec3 b);
double norm(Vec3 a);
double distance(Vec3 a, Vec3 b);
Vec3 xyz(Vec4 p);

using Vertex = std::size_t;
using EdgeKey = std::pair<Vertex, Vertex>;
using Seam = std::pair<std::pair<std::size_t, std::size_t>, std::pair<std::size_t, std::size_t>>;
using Span = std::vector<Vec4>;
using Curve = std::vector<Span>;
using Progress = std::function<void()>;

constexpr double weldSeam = 0.001;
constexpr double splitSeam = 0.00004;

EdgeKey edgeKey(Vertex a, Vertex b);
void tick(const Progress& progress);
Vec3 start(const Curve& curve);
Vec3 end(const Curve& curve);
Curve reverse(Curve curve);
Curve concatenate(Curve a, const Curve& b);
bool containsSpanRun(const Curve& curve, const Curve& part);
std::pair<Span, Span> splitSpan(Span span, double t);
Curve bezierSpans(Span points, std::vector<double> knots, int degree);
Vec3 evaluate(const Span& span, double t);
double localSeamLimit(const Curve& a, const Curve& b);

struct Surface {
    std::string name, parentName, layer;
    int parentId = -1, rootId = -1;
    bool trimmed = false, rectActive = false;
    std::vector<std::vector<Vec4>> cvs; // Homogeneous control points indexed by [v][u].
    std::vector<double> knotsU, knotsV;
    int degreeU = 0, degreeV = 0;
    std::string readError;
};

enum class RecordKind { Ordinary, Pole, Unnamed };
enum class FaceKind { Ordinary, PoleFan, TriangleFan, UnmergedPole };

struct Record {
    int source = -1, rootId = -1;
    std::string name, layer;
    std::array<Vec3, 4> corners;
    std::array<Curve, 4> edges;
    std::array<std::pair<Vec3, Vec3>, 4> handles;
    std::array<Vertex, 4> ids{};
    std::pair<int, int> dimensions{};
    RecordKind kind = RecordKind::Unnamed;
    std::vector<Record> parts;
    bool redundant = false, reviewedPole = false, manualOutline = false;
    std::array<Curve, 4> innerEdges;
};

struct Face {
    std::vector<Vertex> vertices;
    std::vector<Record> sourceRecords;
    FaceKind kind = FaceKind::Ordinary;
};

struct Records {
    std::vector<Record> records;
    std::vector<Vec3> positions;
    std::map<int, std::string> skipped;
    double tolerance = 0;
};

struct Nearest {
    double gap;
    std::size_t index;
    double t;
};

class CurveBudgetExceeded : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Geometry {
public:
    explicit Geometry(long curveSteps = 8000000) : remaining_(curveSteps) {}
    bool budgetExhausted() const { return exhausted_; }
    bool match(const Curve& a, const Curve& b, double limit, const Progress& progress = {});
    bool sharedEdge(const Curve& a, const Curve& b, const Progress& progress = {});
    Nearest nearest(Vec3 point, const Curve& curve, const Progress& progress = {});
    bool smoothSeam(const Record& a, std::size_t i, const Record& b, std::size_t j,
                    const Progress& progress = {});

private:
    long remaining_;
    bool exhausted_ = false;
    std::map<std::tuple<Curve, Curve, double>, bool> matches_;
};

std::vector<int> sourceParts(const Record& record);
void skipRecord(std::map<int, std::string>& skipped, const Record& record, const std::string& reason);
Records makeRecords(const std::vector<Surface>& surfaces, bool mergeRedundant, Geometry& geometry,
                    const Progress& progress = {});
std::vector<Record> mergeGrids(const std::vector<Record>& records, Geometry& geometry,
                               const Progress& progress = {}, const std::set<Seam>* selectedSeams = nullptr);
std::vector<Face> fanFaces(const std::vector<Record>& records, Geometry& geometry,
                           const Progress& progress = {});

}
