#pragma once
// Who keeps a shop and who gives a bed for the night, for the signs on the small map (area_map_rules.h). Numbers only, read out of the
// event scripts of both discs, which agree: the talk with this character opens the shop's page, or lets the party sleep.
#include <cstdint>

namespace toa::area_map
{
    enum class Service : uint8_t
    {
        Shop,
        Bed,
    };
    struct Keeper
    {
        uint16_t map, id; // the character's number in the map's script
        Service service;
        bool room; // the map is a room: the door to it gets the sign too
    };
    // By map, then number.
    inline constexpr Keeper kKeepers[] = {
        {59, 2000, Service::Shop, false}, {59, 2002, Service::Shop, false}, {59, 2156, Service::Shop, false}, {60, 2159, Service::Shop, false},
        {63, 2000, Service::Bed, true}, {63, 2001, Service::Bed, true}, {63, 2002, Service::Bed, true}, {63, 2003, Service::Bed, true},
        {63, 2157, Service::Shop, true}, {74, 2000, Service::Shop, true}, {74, 2001, Service::Shop, true}, {74, 2002, Service::Shop, true},
        {74, 2003, Service::Shop, true}, {74, 2004, Service::Shop, true}, {74, 2005, Service::Shop, true}, {82, 2000, Service::Bed, true},
        {103, 2000, Service::Bed, true}, {139, 2002, Service::Shop, false}, {139, 2003, Service::Shop, false}, {139, 2004, Service::Shop, false},
        {139, 2150, Service::Bed, false}, {139, 2160, Service::Shop, false}, {212, 2005, Service::Shop, false}, {212, 2152, Service::Shop, false},
        {212, 2154, Service::Shop, false}, {212, 2156, Service::Shop, false}, {215, 2001, Service::Shop, false}, {215, 2003, Service::Shop, false},
        {215, 2005, Service::Shop, false}, {220, 2000, Service::Bed, true}, {238, 2000, Service::Bed, true}, {238, 2151, Service::Shop, true},
        {238, 2153, Service::Shop, true}, {238, 2155, Service::Shop, true}, {245, 2000, Service::Bed, true}, {245, 2006, Service::Shop, true},
        {245, 2152, Service::Shop, true}, {245, 2154, Service::Shop, true}, {245, 2155, Service::Shop, true}, {294, 2000, Service::Bed, true},
        {294, 2001, Service::Shop, true}, {295, 2000, Service::Bed, true}, {295, 2001, Service::Shop, true}, {297, 2151, Service::Shop, false},
        {298, 2000, Service::Bed, true}, {298, 2001, Service::Bed, true}, {298, 2150, Service::Bed, true}, {374, 2000, Service::Bed, false},
        {378, 2000, Service::Shop, true}, {378, 2001, Service::Shop, true}, {378, 2002, Service::Shop, true}, {378, 2003, Service::Shop, true},
        {380, 2160, Service::Bed, true}, {387, 2000, Service::Shop, true}, {404, 2150, Service::Bed, true}, {404, 2155, Service::Shop, true},
        {404, 2162, Service::Shop, true}, {439, 2007, Service::Shop, false}, {440, 2000, Service::Shop, true}, {441, 2000, Service::Shop, true},
        {441, 2150, Service::Shop, true}, {445, 2000, Service::Bed, true}, {445, 2151, Service::Shop, true}, {445, 2152, Service::Shop, true},
        {445, 2157, Service::Shop, true}, {465, 2002, Service::Shop, false}, {465, 2003, Service::Shop, false}, {465, 2162, Service::Shop, false},
        {467, 2000, Service::Bed, true}, {472, 2000, Service::Shop, true}, {472, 2001, Service::Shop, true}, {485, 2002, Service::Shop, false},
        {485, 2003, Service::Shop, false}, {486, 2000, Service::Bed, true}, {507, 2000, Service::Shop, false}, {521, 2000, Service::Bed, true},
        {522, 2000, Service::Shop, true}, {529, 2000, Service::Bed, true}, {531, 2000, Service::Shop, true}, {531, 2001, Service::Shop, true},
        {579, 2157, Service::Shop, false}, {584, 2000, Service::Bed, true}, {588, 2002, Service::Shop, true}, {588, 2003, Service::Shop, true},
        {588, 2004, Service::Shop, true}, {601, 2000, Service::Bed, true}, {601, 2001, Service::Bed, true}, {601, 2002, Service::Bed, true},
        {601, 2003, Service::Bed, true}, {615, 2155, Service::Shop, true}, {621, 2020, Service::Bed, true},
    };
}
