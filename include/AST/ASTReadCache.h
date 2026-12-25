#ifndef ASTREADCACHE_H
#define ASTREADCACHE_H

#pragma once

#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AST
{
    // what a reading made of each thing, which forgets everything entered since a mark. there is no erase:
    // what goes, goes with all that came after it
    template <typename Key, typename Value>
    class ReadCache
    {
    public:
        typedef std::unordered_map<Key, Value> Entries;

        typename Entries::iterator find(const Key &key) { return _entries.find(key); }
        typename Entries::const_iterator find(const Key &key) const { return _entries.find(key); }
        typename Entries::iterator begin() { return _entries.begin(); }
        typename Entries::const_iterator begin() const { return _entries.begin(); }
        typename Entries::iterator end() { return _entries.end(); }
        typename Entries::const_iterator end() const { return _entries.end(); }

        bool contains(const Key &key) const { return _entries.contains(key); }
        Value &at(const Key &key) { return _entries.at(key); }

        std::pair<typename Entries::iterator, bool> emplace(const Key &key, Value value)
        {
            const auto entered = _entries.emplace(key, std::move(value));

            if (entered.second) {
                _order.push_back(key);
            }

            return entered;
        }

        Value &operator[](const Key &key) { return emplace(key, Value {}).first->second; }

        size_t mark() const { return _order.size(); }

        void forget_since(size_t mark)
        {
            while (_order.size() > mark) {
                _entries.erase(_order.back());
                _order.pop_back();
            }
        }

    private:
        Entries _entries;
        std::vector<Key> _order;
    };
};

#endif
