#pragma once
#include "RenderPass.h"
#include <algorithm>
#include <functional>
#include <initializer_list>
#include <span>
#include <vector>

// Borrowed objects must outlive execution. Presets keep concrete objects beside this list.
class Passes
{
  public:
    Passes() = default;
    Passes(std::initializer_list<std::reference_wrapper<RenderPass>> passes)
    {
        for (auto pass : passes)
            Add(pass.get());
    }
    Passes(const Passes &) = delete;
    Passes &operator=(const Passes &) = delete;
    void Add(RenderPass &pass)
    {
        if (Contains(pass))
            throw std::runtime_error("Pass instance was added twice");
        Edit(
            [this, &pass]
            {
                if (!Contains(pass))
                    items_.push_back(&pass);
            });
    }
    bool Remove(RenderPass &pass)
    {
        bool exists = Contains(pass);
        Edit([this, &pass] { std::erase(items_, &pass); });
        return exists;
    }
    void Clear()
    {
        Edit([this] { items_.clear(); });
    }
    void MoveBefore(RenderPass &pass, RenderPass &before)
    {
        if (!Contains(pass) || !Contains(before))
            throw std::runtime_error("Unregistered Pass");
        Edit(
            [this, &pass, &before]
            {
                if (&pass == &before)
                    return;
                std::erase(items_, &pass);
                items_.insert(std::find(items_.begin(), items_.end(), &before), &pass);
            });
    }
    bool Contains(const RenderPass &pass) const
    {
        return std::find(items_.begin(), items_.end(), &pass) != items_.end();
    }
    std::span<RenderPass *const> Items() const { return items_; }
    uint64_t Revision() const { return revision_; }
    template <class T> T *Find() const
    {
        for (auto *pass : items_)
            if (auto *result = dynamic_cast<T *>(pass))
                return result;
        return nullptr;
    }

  private:
    friend class Pipeline;
    bool executing_ = false;
    uint64_t revision_ = 0;
    std::vector<RenderPass *> items_;
    std::vector<std::function<void()>> pending_;
    void Edit(std::function<void()> operation)
    {
        if (executing_)
            pending_.push_back(std::move(operation));
        else
        {
            operation();
            ++revision_;
        }
    }
    void ApplyPending()
    {
        auto changes = std::move(pending_);
        pending_.clear();
        for (auto &change : changes)
        {
            change();
            ++revision_;
        }
    }
    void Begin() { executing_ = true; }
    void End() { executing_ = false; }
};
