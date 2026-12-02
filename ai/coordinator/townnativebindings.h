#pragma once

#include "ai/coordinator/capturedanger.h"
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace Coordinator
{
    struct TownStockKeyHash
    {
        std::size_t operator()(const std::tuple<int,int,int> &key) const noexcept
        {
            constexpr std::uint64_t MIX_A=0x9e3779b97f4a7c15ULL;
            constexpr std::uint64_t MIX_B=0xbf58476d1ce4e5b9ULL;
            constexpr int HASH_SHIFT=30;
            const auto a=static_cast<std::uint64_t>(static_cast<std::uint32_t>(std::get<0>(key)));
            const auto b=static_cast<std::uint64_t>(static_cast<std::uint32_t>(std::get<1>(key)));
            const auto c=static_cast<std::uint64_t>(static_cast<std::uint32_t>(std::get<2>(key)));
            std::uint64_t h=a^(b*MIX_A);
            h^=c*MIX_B;
            h^=h>>HASH_SHIFT;
            return static_cast<std::size_t>(h);
        }
    };

    template<class Key, class Value, class Return, class... Arguments>
    struct TownNativeMemo
    {
        using Keys=Key;
        using Values=Value;
        static constexpr bool USE_HASH=std::is_same_v<Key,std::tuple<int,int,int>>;
        template<class V> using RebindMap=std::conditional_t<USE_HASH,std::unordered_map<Key,V,TownStockKeyHash>,std::map<Key,V>>;
        using Map=RebindMap<Value>;
        Map values;
        std::function<Return(Map &, Arguments...)> invoke;
        Return operator()(Arguments... args) { return invoke(values, args...); }
    };

    struct TownDefenseGrid
    {
        int width{},height{};
        TerrainDefenseRule base{};
        std::vector<int> tileStars;
        std::vector<std::uint8_t> unitUsesDefense;

        TerrainDefenseRule lookup(int actor,TilePoint tile) const
        {
            TerrainDefenseRule out=base;
            if(actor>=0 && actor<static_cast<int>(unitUsesDefense.size()) &&
               unitUsesDefense[static_cast<std::size_t>(actor)]!=0 &&
               tile.x>=0 && tile.x<width && tile.y>=0 && tile.y<height)
                out.stars=tileStars[static_cast<std::size_t>(tile.y*width+tile.x)];
            return out;
        }
    };

    using TownStockKey=std::tuple<int,int,int>;
    using TownStockWeapon=TownNativeMemo<TownStockKey,double,double,int,int,int>;
    using TownStockSlots=TownNativeMemo<TownStockKey,std::array<double,2>,std::array<double,2>,int,int,int>;
    struct TownStockDefense : TownNativeMemo<TownStockKey,TerrainDefenseRule,TerrainDefenseRule,int,TilePoint>
    {
        std::shared_ptr<const TownDefenseGrid> grid;
    };
}
