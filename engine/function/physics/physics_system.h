#pragma once

#include <memory>

class Scene;

class PhysicsSystem {
public:
    PhysicsSystem();
    ~PhysicsSystem();

    void update(Scene& scene, float delta_time);
    void clear();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
