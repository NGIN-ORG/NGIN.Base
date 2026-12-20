#include <NGIN/Memory/EpochReclaimer.hpp>

#include <utility>

namespace NGIN::Memory
{
    EpochReclaimer& EpochReclaimer::Instance()
    {
        static EpochReclaimer domain;
        return domain;
    }

    EpochReclaimer::Guard::Guard()
    {
        auto&           domain = Instance();
        std::lock_guard lock(domain.m_mutex);
        m_epoch    = domain.m_epoch;
        m_previous = domain.m_last;
        if (m_previous)
            m_previous->m_next = this;
        else
            domain.m_first = this;
        domain.m_last = this;
    }

    EpochReclaimer::Guard::~Guard()
    {
        auto&           domain = Instance();
        std::lock_guard lock(domain.m_mutex);
        if (m_previous)
            m_previous->m_next = m_next;
        else
            domain.m_first = m_next;
        if (m_next)
            m_next->m_previous = m_previous;
        else
            domain.m_last = m_previous;
    }

    void EpochReclaimer::Retire(void* pointer, std::function<void(void*)> deleter)
    {
        if (!pointer)
            return;
        // Allocate before taking the lock. After the splice, ownership has
        // transferred and even the automatic drain must not allocate.
        std::list<RetiredNode> batch;
        batch.push_back({pointer, std::move(deleter), 0});
        {
            std::lock_guard lock(m_mutex);
            batch.front().epoch = m_epoch++;
            m_pending.splice(m_pending.end(), batch);
            if (m_pending.size() % 32 != 0)
                return;
        }
        Drain(batch);
    }

    void EpochReclaimer::ForceDrain()
    {
        std::list<RetiredNode> batch;
        Drain(batch);
    }

    void EpochReclaimer::Drain(std::list<RetiredNode>& batch)
    {
        {
            std::lock_guard lock(m_mutex);
            while (!m_pending.empty() && (!m_first || m_pending.front().epoch < m_first->m_epoch))
                batch.splice(batch.end(), m_pending, m_pending.begin());
        }
        for (auto& node: batch)
            if (node.deleter)
                node.deleter(node.pointer);
    }
}// namespace NGIN::Memory
