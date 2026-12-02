#pragma once
#include <array>
#include "types.hpp"
#include "addr.hpp"
#include "sumcache.hpp"
#include "pricemeta.hpp"
#include "instructions.hpp"


struct IdVolMap { // also not RTL yet
    std::unordered_map<IDVol_key_t, Line > ram ;
    LineSumMap  line_sum;
    LevelSumMap level_sum;
    LevelSumMap tail;                             // use LevelSumMap to replace
    BookMeta    meta;

    void reset();

    // read through, does not fill cache line(since it does not exist yet)
    Qty_t    slot_volume      (CanonicalAddr_t addr);   // 单槽，从 ram 读
    Line     read_line        (CanonicalAddr_t addr);   // 整 line 快照
    QtySum_t line_sum_ram     (CanonicalAddr_t addr);   // line_sum.read_single_through
    QtySum_t level_sum_ram    (CanonicalAddr_t addr);   // level_sum.read_single_through
    QtySum_t tail_ram         (CanonicalAddr_t addr);   // tail.read_single_through
    std::array<QtySum_t,16>  read_line_sum_row (CanonicalAddr_t addr);  // line_sum.read_row_through
    std::array<QtySum_t,16>  read_level_sum_row(CanonicalAddr_t addr);  // level_sum.read_row_through
    std::optional<Pos_t>   meta_head_line(LevelAddr_t level);         // meta.get_meta_head_line
    void set_meta_head_line(LevelAddr_t level, Pos_t head_line);              // meta.set_meta_head_line
    CanonicalBookSnapshot get_snapshot(Sym_t sym);

    // write-immediate
    void         take_line   (CanonicalAddr_t addr, VolLine delta_vec, QtySum_t delta_sum);// delta_vec and delta_sum is negtive delta, that is, the consumed delta
    void         insert_slot (CanonicalAddr_t addr, OrderID_t id, Qty_t vol);
    CancelResult cancel_slot (CanonicalAddr_t addr, OrderID_t id);
    CancelResult cancel_slot_with_volume(CanonicalAddr_t addr, OrderID_t id, Qty_t vol);
};

inline void IdVolMap::reset()
{
    line_sum.reset();
    level_sum.reset();
    tail.reset();
    meta.reset();
    ram.clear();
}

inline void IdVolMap::take_line(CanonicalAddr_t addr, VolLine delta_vec, QtySum_t delta_sum)
{
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    const IDVolCacheView view = IDVolCacheIndexing(addr);
    const IDVol_key_t key = get_IDVol_key(view);
    //assert(ram.find(key) != ram.end()); // empty line cannot be take
    const Line old_line = ram[key];
    Line new_line = Line();
    bool non_empty = false;
    new_line.IDs = old_line.IDs;
    for(size_t i = 0; i < 16; i++){
        new_line.Vols[i] = old_line.Vols[i] - delta_vec[i];
        non_empty |= (new_line.Vols[i] != 0);
    }
    if(non_empty)ram[key] = new_line;
    else ram.erase(key);

    const QtySum_t old_line_sum = line_sum.read_single_through(LineSumCacheIndexing(addr_structured)); //actually can be non-read-through
    const QtySum_t old_level_sum = level_sum.read_single_through(LevelSumCacheIndexing(addr_structured));
    line_sum.apply_delta(LineSumCacheIndexing(addr_structured), -QtyDelta_t(delta_sum));
    level_sum.apply_delta(LevelSumCacheIndexing(addr_structured), -QtyDelta_t(delta_sum));

    const QtySum_t new_line_sum = old_line_sum - QtyDelta_t(delta_sum); //actually can be non-read-through
    const QtySum_t new_level_sum = old_level_sum - QtyDelta_t(delta_sum);
    meta.sync_level_after_write(addr_structured.side, addr_structured.price, key, new_level_sum, new_line_sum, std::nullopt);
}

inline void IdVolMap::insert_slot(CanonicalAddr_t addr, OrderID_t id, Qty_t vol)
{
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    const IDVolCacheView view = IDVolCacheIndexing(addr);
    const IDVol_key_t key = get_IDVol_key(view);
    const IDVol_offset_t offset = view.offset;
    const Pos_t old_tail = tail.read_single_through(LevelSumCacheIndexing(addr_structured));
    assert(old_tail == addr_structured.pos);
    Line & line = ram[key];//if not exist, map will insert one empty line.
    line.IDs[offset] = id;
    line.Vols[offset] = vol;

    const QtySum_t old_line_sum = line_sum.read_single_through(LineSumCacheIndexing(addr_structured)); //actually can be non-read-through
    const QtySum_t old_level_sum = level_sum.read_single_through(LevelSumCacheIndexing(addr_structured));
    line_sum.apply_delta(LineSumCacheIndexing(addr_structured), vol);
    level_sum.apply_delta(LevelSumCacheIndexing(addr_structured), vol);

    const QtySum_t new_line_sum = old_line_sum + vol;
    const QtySum_t new_level_sum = old_level_sum + vol;
    meta.sync_level_after_write(addr_structured.side, addr_structured.price, key, new_level_sum, new_line_sum, old_tail + 1);

    tail.apply_delta(LevelSumCacheIndexing(addr_structured), 1);
}

inline CancelResult IdVolMap::cancel_slot_with_volume(CanonicalAddr_t addr, OrderID_t id, Qty_t vol)
{
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    const IDVolCacheView view = IDVolCacheIndexing(addr);
    const IDVol_key_t key = get_IDVol_key(view);
    const IDVol_offset_t offset = view.offset;
    if(ram.find(key) == ram.end()) // not find error, either wrong instruction or the line is already cleaned up
        return CancelResult{
            .found = false,
            .order_id = 0,
            .volume_removed = 0
        };

    Line line = ram[key];
    if(id != line.IDs[offset]) // id not match error
        return CancelResult{
            .found = false,
            .order_id = 0,
            .volume_removed = 0
        };
    const Qty_t canceled_vol = std::min(vol, line.Vols[offset]);
    line.Vols[offset] -= canceled_vol;
    bool non_empty = false;
    for(size_t i = 0; i < 16; i++){
        non_empty |= (line.Vols[i] != 0);
    }
    if(non_empty)ram[key] = line;
    else ram.erase(key);

    const QtySum_t old_line_sum = line_sum.read_single_through(LineSumCacheIndexing(addr_structured)); //actually can be non-read-through
    const QtySum_t old_level_sum = level_sum.read_single_through(LevelSumCacheIndexing(addr_structured));
    line_sum.apply_delta(LineSumCacheIndexing(addr_structured), -QtyDelta_t(canceled_vol));
    level_sum.apply_delta(LevelSumCacheIndexing(addr_structured), -QtyDelta_t(canceled_vol));

    const QtySum_t new_line_sum = old_line_sum - QtyDelta_t(canceled_vol);
    const QtySum_t new_level_sum = old_level_sum - QtyDelta_t(canceled_vol);
    meta.sync_level_after_write(addr_structured.side, addr_structured.price, key, new_level_sum, new_line_sum, std::nullopt);

    return CancelResult{
        .found = bool(canceled_vol),
        .order_id = id,
        .volume_removed = canceled_vol
    };
}

inline CancelResult IdVolMap::cancel_slot(CanonicalAddr_t addr, OrderID_t id)
{
    return cancel_slot_with_volume(addr, id, Qty_max);
}

inline Qty_t IdVolMap::slot_volume(CanonicalAddr_t addr){
    const IDVolCacheView view = IDVolCacheIndexing(addr);
    const IDVol_key_t key = get_IDVol_key(view);
    if(ram.find(key) == ram.end())return 0;
    return ram[key].Vols[view.offset];
}

inline Line     IdVolMap::read_line        (CanonicalAddr_t addr){
    const IDVolCacheView view = IDVolCacheIndexing(addr);
    const IDVol_key_t key = get_IDVol_key(view);
    if(ram.find(key) == ram.end())return Line();
    return ram[key];
}

inline QtySum_t IdVolMap::line_sum_ram     (CanonicalAddr_t addr){
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    return line_sum.read_single_through(LineSumCacheIndexing(addr_structured));
}

inline QtySum_t IdVolMap::level_sum_ram    (CanonicalAddr_t addr){
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    return level_sum.read_single_through(LevelSumCacheIndexing(addr_structured));
}
inline QtySum_t IdVolMap::tail_ram         (CanonicalAddr_t addr){
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    return tail.read_single_through(LevelSumCacheIndexing(addr_structured));
}
inline std::array<QtySum_t,16>  IdVolMap::read_line_sum_row (CanonicalAddr_t addr){
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    return line_sum.read_row_through(LineSumCacheIndexing(addr_structured));}

inline std::array<QtySum_t,16>  IdVolMap::read_level_sum_row(CanonicalAddr_t addr){
    const CanonicalAddrStructured addr_structured = CanonicalAddrUnpack(addr);
    return level_sum.read_row_through(LevelSumCacheIndexing(addr_structured));
}
inline std::optional<Pos_t>     IdVolMap::meta_head_line(LevelAddr_t level){
    const LevelAddrStructured addr_structured = LevelAddrUnpack(level);
    return meta.get_meta_head_line(addr_structured.side, addr_structured.price);
}
inline void IdVolMap::set_meta_head_line(LevelAddr_t level, Pos_t head_line){
    const LevelAddrStructured addr_structured = LevelAddrUnpack(level);
    meta.set_meta_head_line(addr_structured.side, addr_structured.price, head_line);
}

inline CanonicalBookSnapshot IdVolMap::get_snapshot(Sym_t sym)
{
    std::array <std::optional<Price_t>, SNAPSHOT_LEVELS> bid;
    std::array <std::optional<Price_t>, SNAPSHOT_LEVELS> ask;
    bid[0] = meta.best_bid();
    ask[0] = meta.best_ask();
    std::array <QtySum_t, SNAPSHOT_LEVELS> bid_qty;
    std::array <QtySum_t, SNAPSHOT_LEVELS> ask_qty;
    bid_qty[0] = level_sum.read_single_through(
        LevelSumCacheIndexing(CanonicalAddrStructured{
        .sym   = sym            ,
        .side  = Side_t::Buy    ,
        .price = bid[0].value_or(0),
        .pos   = 0
    }));
    ask_qty[0] = level_sum.read_single_through(
        LevelSumCacheIndexing(CanonicalAddrStructured{
        .sym   = sym            ,
        .side  = Side_t::Sell   ,
        .price = ask[0].value_or(0),
        .pos   = 0
    }));
    for(size_t i = 1; i < SNAPSHOT_LEVELS; i++){
        if(ask[i-1].has_value()){
            ask[i] = meta.next_ask_after(ask[i-1].value(), Price_max);
            ask_qty[i] = level_sum.read_single_through(
                LevelSumCacheIndexing(CanonicalAddrStructured{
                    .sym   = sym            ,
                    .side  = Side_t::Sell   ,
                    .price = ask[i].value_or(0),
                    .pos   = 0
            }));
        }
        else{
            ask[i] = std::nullopt;
            ask_qty[i] = 0;
        }

        if(bid[i-1].has_value()){
            bid[i] = meta.next_ask_after(bid[i-1].value(), Price_min);
            bid_qty[i] = level_sum.read_single_through(
                LevelSumCacheIndexing(CanonicalAddrStructured{
                    .sym   = sym            ,
                    .side  = Side_t::Sell   ,
                    .price = bid[i].value_or(0),
                    .pos   = 0
                }));
        }
        else{
            bid[i] = std::nullopt;
            bid_qty[i] = 0;
        }
    }
    /*
    const std::optional<Price_t> bid = meta.best_bid();
    const std::optional<Price_t> ask = meta.best_ask();
    const LevelSumCacheView bid_level = LevelSumCacheIndexing(CanonicalAddrStructured{
        .sym   = sym            ,
        .side  = Side_t::Buy    ,
        .price = bid.value_or(0),
        .pos   = 0
    });
    const LevelSumCacheView ask_level = LevelSumCacheIndexing(CanonicalAddrStructured{
        .sym   = sym            ,
        .side  = Side_t::Sell   ,
        .price = ask.value_or(0),
        .pos   = 0
    });
    return CanonicalBookSnapshot{
        .bid_price = bid,
        .ask_price = ask,
        .bid_qty   = level_sum.read_single_through(bid_level),
        .ask_qty   = level_sum.read_single_through(ask_level)
    };*/
}
