#include "UserGraphDump.h"

#include "lua.h"

#include "lgc.h"
#include "lobject.h"
#include "lstate.h"
#include "ltable.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

// A new field in either means deciding whether dump_thread should show it
#if defined(__LP64__) && !defined(_WIN32)
static_assert(sizeof(lua_State) == 136, "lua_State changed, revisit dump_thread");
static_assert(sizeof(CallInfo) == 48, "CallInfo changed, revisit dump_thread");
#endif

namespace
{
struct Graph
{
    // What the walk reported, in its order, and the size it charged for each
    std::vector<GCObject*> walked;
    std::unordered_map<const GCObject*, size_t> sizes;

    // Objects are numbered as the dump first mentions them and printed in
    // that order. The walk's own order follows how a table's hash happens to
    // be laid out, which a round trip doesn't keep.
    std::vector<GCObject*> numbered;
    std::unordered_map<const GCObject*, size_t> ids;
};
} // namespace

static void appendf(std::string& out, const char* fmt, ...)
{
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    out += buf;
}

static const char* type_name(uint8_t tt)
{
    switch (tt)
    {
    case LUA_TSTRING:
        return "string";
    case LUA_TTABLE:
        return "table";
    case LUA_TFUNCTION:
        return "function";
    case LUA_TUSERDATA:
        return "userdata";
    case LUA_TTHREAD:
        return "thread";
    case LUA_TBUFFER:
        return "buffer";
    case LUA_TCLASS:
        return "class";
    case LUA_TOBJECT:
        return "object";
    case LUA_TPROTO:
        return "proto";
    case LUA_TUPVAL:
        return "upval";
    default:
        return "unknown";
    }
}

static void append_string(std::string& out, const TString* ts)
{
    const unsigned int shown = ts->len < 48 ? ts->len : 48;
    appendf(out, "str(%u,%08x,\"", ts->len, ts->hash);
    for (unsigned int i = 0; i < shown; ++i)
    {
        unsigned char c = (unsigned char)ts->data[i];
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\')
            out += (char)c;
        else
            appendf(out, "\\x%02x", c);
    }
    out += "\")";
}

static size_t number_object(Graph& graph, GCObject* gco)
{
    auto it = graph.ids.find(gco);
    if (it != graph.ids.end())
        return it->second;

    size_t id = graph.numbered.size();
    graph.ids.emplace(gco, id);
    graph.numbered.push_back(gco);
    return id;
}

// A user object by its number, anything else by what little is stable about it
static void append_ref(std::string& out, Graph& graph, GCObject* gco)
{
    if (!gco)
    {
        out += "none";
        return;
    }

    if (graph.sizes.count(gco))
    {
        appendf(out, "#%zu", number_object(graph, gco));
        return;
    }

    out += "sys:";
    if (gco->gch.tt == LUA_TSTRING)
        append_string(out, gco2ts(gco));
    else
        out += type_name(gco->gch.tt);
}

#define append_objref(out, graph, o) \
    do \
    { \
        auto* append_objref_ptr = (o); \
        append_ref(out, graph, append_objref_ptr ? obj2gco(append_objref_ptr) : nullptr); \
    } while (0)

static void append_value(std::string& out, Graph& graph, const TValue* v)
{
    switch (ttype(v))
    {
    case LUA_TNIL:
        out += "nil";
        break;
    case LUA_TBOOLEAN:
        out += bvalue(v) ? "true" : "false";
        break;
    case LUA_TNUMBER:
        appendf(out, "%.17g", nvalue(v));
        break;
    case LUA_TVECTOR:
    {
        const float* vec = vvalue(v);
        out += "vec(";
        for (int i = 0; i < LUA_VECTOR_SIZE; ++i)
            appendf(out, i ? ",%.9g" : "%.9g", vec[i]);
        out += ")";
        break;
    }
    case LUA_TLIGHTUSERDATA:
        appendf(out, "lud(%d,%p)", lightuserdatatag(v), pvalue(v));
        break;
    default:
        append_ref(out, graph, gcvalue(v));
        break;
    }
}

static void append_values(std::string& out, Graph& graph, const TValue* values, size_t count)
{
    out += "[";
    for (size_t i = 0; i < count; ++i)
    {
        if (i)
            out += " ";
        append_value(out, graph, &values[i]);
    }
    out += "]";
}

static void dump_table(std::string& out, Graph& graph, lua_State* L, LuaTable* h)
{
    appendf(out, " readonly=%d safeenv=%d meta=", h->readonly, h->safeenv);
    append_objref(out, graph, h->metatable);

    out += " array=";
    append_values(out, graph, h->array, (size_t)h->sizearray);

    // In the order a script would iterate them
    out += " hash={";
    if (h->node != &luaH_dummynode)
    {
        bool first = true;
        for (int i = 0; i < sizenode(h); ++i)
        {
            int node_idx = i;
            if (ghaveiterorder(h))
            {
                node_idx = h->iterorder[i].node_idx;
                if (node_idx == ITERORDER_EMPTY)
                    continue;
            }

            const LuaNode* n = &h->node[node_idx];
            if (ttisnil(&n->val))
                continue;
            if (!first)
                out += " ";
            first = false;

            TValue key;
            getnodekey(L, &key, n);
            append_value(out, graph, &key);
            out += "=";
            append_value(out, graph, &n->val);
        }
    }
    out += "}";
}

static void dump_closure(std::string& out, Graph& graph, Closure* cl)
{
    out += " env=";
    append_objref(out, graph, cl->env);

    if (cl->isC)
    {
        out += " C name=";
        append_objref(out, graph, cl->c.debugname);
        appendf(out, " cont=%d upvals=", cl->c.cont != nullptr);
        append_values(out, graph, cl->c.upvals, cl->nupvalues);
    }
    else
    {
        Proto* p = cl->l.p;
        out += " Lua source=";
        append_objref(out, graph, p->source);
        appendf(out, " line=%d upvals=", p->linedefined);
        append_values(out, graph, cl->l.uprefs, cl->nupvalues);
    }
}

static void dump_thread(std::string& out, Graph& graph, lua_State* th)
{
    appendf(out, " status=%d top=%td base=%td gt=", th->status, th->top - th->stack, th->base - th->stack);
    append_objref(out, graph, th->gt);
    out += " finalizers=";
    append_objref(out, graph, th->finalizers);

    out += " stack=";
    append_values(out, graph, th->stack, (size_t)(th->top - th->stack));

    out += " openupvals=[";
    for (UpVal* uv = th->openupval; uv; uv = uv->u.open.threadnext)
    {
        appendf(out, uv == th->openupval ? "%td:" : " %td:", uv->v - th->stack);
        append_objref(out, graph, uv);
    }
    out += "]";

    for (CallInfo* ci = th->base_ci; ci <= th->ci; ++ci)
    {
        appendf(
            out,
            "\n    ci[%td] func=%td base=%td top=%td",
            ci - th->base_ci,
            ci->func - th->stack,
            ci->base - th->stack,
            ci->top - th->stack
        );

        // luau_precall never sets the rest up for base_ci[0]
        if (!ttisfunction(ci->func))
            continue;

        appendf(out, " nresults=%d flags=%x", ci->nresults, ci->flags);
        if (isLua(ci))
            appendf(out, " pc=%td", ci->savedpc - ci->p->code);
        else
            appendf(out, " errfunc=%d", ci->errfunc);
    }
}

static void dump_node(std::string& out, Graph& graph, lua_State* L, GCObject* gco)
{
    appendf(out, "#%zu %s size=%zu", graph.ids[gco], type_name(gco->gch.tt), graph.sizes[gco]);

    switch (gco->gch.tt)
    {
    case LUA_TSTRING:
        out += " ";
        append_string(out, gco2ts(gco));
        break;
    case LUA_TTABLE:
        dump_table(out, graph, L, gco2h(gco));
        break;
    case LUA_TFUNCTION:
        dump_closure(out, graph, gco2cl(gco));
        break;
    case LUA_TUSERDATA:
        appendf(out, " tag=%d len=%d meta=", gco2u(gco)->tag, gco2u(gco)->len);
        append_objref(out, graph, gco2u(gco)->metatable);
        break;
    case LUA_TTHREAD:
        dump_thread(out, graph, gco2th(gco));
        break;
    case LUA_TBUFFER:
    {
        // FNV-1a
        uint32_t hash = 2166136261u;
        for (unsigned int i = 0; i < gco2buf(gco)->len; ++i)
            hash = (hash ^ (unsigned char)gco2buf(gco)->data[i]) * 16777619u;
        appendf(out, " len=%u hash=%08x", gco2buf(gco)->len, hash);
        break;
    }
    case LUA_TUPVAL:
    {
        UpVal* uv = gco2uv(gco);
        out += upisopen(uv) ? " open value=" : " closed value=";
        append_value(out, graph, uv->v);
        break;
    }
    default:
        break;
    }

    out += "\n";
}

std::string dumpUserGraph(lua_State* L)
{
    Graph graph;
    luaC_enumreachableuserallocs(
        L,
        &graph,
        [](void* context, GCObject* ptr, uint8_t tt, uint8_t memcat, size_t size)
        {
            Graph* g = (Graph*)context;
            g->walked.push_back(ptr);
            g->sizes.emplace(ptr, size);
        },
        nullptr
    );

    // The walk only reports the root when the thread object itself is a user allocation
    GCObject* root = obj2gco(L);
    if (!graph.sizes.count(root))
        graph.sizes.emplace(root, luaC_calclogicalgcosize(root));

    std::string out;
    size_t printed = 0;
    auto print_numbered = [&]()
    {
        // Printing a node numbers whatever it mentions first
        for (; printed < graph.numbered.size(); ++printed)
            dump_node(out, graph, L, graph.numbered[printed]);
    };

    number_object(graph, root);
    print_numbered();

    // Whatever the walk reached through something the dump doesn't show
    for (GCObject* gco : graph.walked)
    {
        if (graph.ids.count(gco))
            continue;
        out += "unmentioned ";
        number_object(graph, gco);
        print_numbered();
    }

    return out;
}
