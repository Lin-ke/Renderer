#pragma once

#include <memory>
#include <vector>

class Scene;
class TransformComponent;

struct BucketDemo {
    std::shared_ptr<Scene> scene;
    std::vector<TransformComponent*> balls;

    size_t count_balls_inside() const;
};

BucketDemo make_bucket_demo();
