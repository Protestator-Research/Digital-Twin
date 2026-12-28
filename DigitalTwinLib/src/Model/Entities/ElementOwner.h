// Owner of the elements of a model (packages, components, ports, variables, functions).
//
// The elements of a model point at each other in every direction: a variable that several component instances share,
// a function and its return variable, a variable and the functions it is an argument of. None of these pointers owns.
// All elements are owned by one ElementOwner (a member of DigitalTwinModel) and live as long as it does.
#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "IDigitalTwinElement.h"

namespace DigitalTwin::Model {
    class ElementOwner {
    public:
        ElementOwner() = default;
        ElementOwner(const ElementOwner&) = delete;
        ElementOwner& operator=(const ElementOwner&) = delete;

        /** Creates an element that this owner owns. The pointer is valid until the owner is destroyed or destroy() is called. */
        template <typename T, typename... Args>
        T* create(Args&&... args)
        {
            return adopt(std::make_unique<T>(std::forward<Args>(args)...));
        }

        /** Takes over an element, nullptr stays nullptr. */
        template <typename T>
        T* adopt(std::unique_ptr<T> element)
        {
            T* const raw = element.get();
            if (raw != nullptr)
                Elements.push_back(std::move(element));
            return raw;
        }

        /**
         * Destroys one element before the owner goes away. Nothing may point at it any more. An element this owner
         * does not own (or nullptr) is ignored.
         */
        void destroy(const IDigitalTwinElement* element)
        {
            const auto found = std::find_if(Elements.begin(), Elements.end(),
                                            [element](const auto& owned) { return owned.get() == element; });
            if (found != Elements.end())
                Elements.erase(found);
        }

        std::size_t size() const { return Elements.size(); }

    private:
        std::vector<std::unique_ptr<IDigitalTwinElement>> Elements;
    };
}
