using Frosty.Core;
using LevelEditorPlugin.Entities;
using LevelEditorPlugin.Render;
using LevelEditorPlugin.Render.Proxies;
using LevelEditorPlugin.Screens;
using SharpDX;
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;

namespace LevelEditorPlugin.BF1Core.Utils;

/// <summary>
/// 一键导出当前加载关卡的 完整 3D 地形 + 不可破坏静态建筑 + 可破坏墙体/栅栏/家具/障碍物 为分层 Wavefront OBJ：
///   g Terrain       : 永不破坏的 3D 地形
///   g StaticSolid   : 不可破坏的城堡主楼、地板、楼梯、承重柱、岩石、大树
///   g Destructible  : 可破坏围栏(ChateauFenceLong 等)、家具、箱子、沙袋、砖墙、木障、Breakable/Banger 实体
/// 坐标系：原生 Frostbite 世界坐标 (X, Y, Z)，Y-Up，米，与游戏实机 1:1 对齐。
/// </summary>
public static class NavMeshObjExporter
{
    public sealed class ExportStats
    {
        public int TerrainChunks;
        public long TerrainTriangles;
        public int StaticMeshes;
        public long StaticTriangles;
        public int DestructibleMeshes;
        public long DestructibleTriangles;
        public int SkippedFiltered;
    }

    private static readonly Dictionary<Type, PropertyInfo> meshPropCache = [];

    private static string GetFullEntityName(Entity entity)
    {
        if (entity == null) return "";
        string n1 = entity.DisplayName ?? "";
        string n2 = entity.Parent?.DisplayName ?? "";
        string n3 = "";

        Type t = entity.GetType();
        if (!meshPropCache.TryGetValue(t, out PropertyInfo pi))
        {
            pi = t.GetProperty("Mesh", BindingFlags.Public | BindingFlags.Instance);
            meshPropCache[t] = pi;
        }
        if (pi != null)
        {
            try
            {
                if (pi.GetValue(entity) is Assets.Asset meshAsset && !string.IsNullOrEmpty(meshAsset.Name))
                    n3 = meshAsset.Name;
            }
            catch { }
        }
        return $"{n1} {n2} {n3}";
    }

    private static bool ShouldSkipForNavMesh(string fullName)
    {
        if (string.IsNullOrEmpty(fullName)) return false;
        /* 过滤：可开关门板(door/shutter)、玻璃、草皮花草、布料旗帜、特效贴花、破坏碎块 */
        return fullName.IndexOf("door", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("shutter", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("grass", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("flower", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("weed", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("fern", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("cloth", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("flag", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("banner", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("curtain", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("decal", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("fx_", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("backdrop", StringComparison.OrdinalIgnoreCase) >= 0
            || fullName.IndexOf("cluster", StringComparison.OrdinalIgnoreCase) >= 0;
    }

    private static bool HasNativeDestruction(FrostySdk.Ebx.GameObjectData data)
    {
        if (data == null) return false;
        string typeName = data.GetType().Name;
        if (typeName.IndexOf("Breakable", StringComparison.OrdinalIgnoreCase) >= 0 ||
            typeName.IndexOf("Banger", StringComparison.OrdinalIgnoreCase) >= 0 ||
            typeName.IndexOf("Destruct", StringComparison.OrdinalIgnoreCase) >= 0)
            return true;

        if (data is FrostySdk.Ebx.StaticModelEntityData smd)
        {
            if (smd.PartLinks != null && smd.PartLinks.Count > 0)
                return true;
            if (smd.PhysicsPartInfos != null && smd.PhysicsPartInfos.Count > 1)
                return true;
            if (smd.Components != null)
            {
                foreach (var pref in smd.Components)
                {
                    if (pref.Type == FrostySdk.IO.PointerRefType.Internal && pref.Internal != null)
                    {
                        string cn = pref.Internal.GetType().Name;
                        if (cn.IndexOf("PartComponent", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            cn.IndexOf("HealthComponent", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            cn.IndexOf("Destruct", StringComparison.OrdinalIgnoreCase) >= 0)
                            return true;
                    }
                }
            }
        }
        return false;
    }

    private static bool IsDestructibleEntity(Entity entity, ModelRenderProxy mp, string fullName)
    {
        if (entity == null) return false;

        /* 1. 独立可破坏实体类型 */
        if (entity is BreakableModelEntity || entity is BangerEntity || entity is DynamicModelEntity)
            return true;

        /* 2. 名称明确为可破坏围栏/家具/箱子/沙袋/障碍物（现在能正确读到 StaticModelGroupElementEntity 的真实蓝图名！） */
        if (fullName.IndexOf("fence", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("balustrade", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("railing", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("barricade", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("sandbag", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("barbed", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("furniture", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("crate", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("barrel", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("cart", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("wagon", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("hedge", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("destruct", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("breakable", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("woodwall", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("brickwall", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("stonewall", StringComparison.OrdinalIgnoreCase) >= 0 ||
            fullName.IndexOf("gardenwall", StringComparison.OrdinalIgnoreCase) >= 0)
            return true;

        /* 3. 寒霜原生破坏属性 + 尺寸过滤（避免把整座几十米宽的多层城堡主楼地板/楼梯划进可破坏区！） */
        if (HasNativeDestruction(entity.Data))
        {
            BoundingBox bb = mp.BoundingBox;
            Vector3 sz = bb.Maximum - bb.Minimum;
            bool isGiantBuilding = (sz.X > 18.0f || sz.Z > 18.0f || sz.Y > 10.0f);
            bool isStructuralFloor = fullName.IndexOf("floor", StringComparison.OrdinalIgnoreCase) >= 0
                                  || fullName.IndexOf("stair", StringComparison.OrdinalIgnoreCase) >= 0
                                  || fullName.IndexOf("bridge", StringComparison.OrdinalIgnoreCase) >= 0
                                  || fullName.IndexOf("terrace", StringComparison.OrdinalIgnoreCase) >= 0;
            if (!isGiantBuilding && !isStructuralFloor)
                return true;
        }

        return false;
    }

    private static bool WriteModelProxy(ModelRenderProxy mp, StreamWriter sw, CultureInfo inv,
                                        ref long vBase, ref long triCount)
    {
        MeshRenderable mr = mp.RenderData;
        if (mr == null || mr.Lods == null || mr.Lods.Count == 0)
            return false;

        MeshLodRenderable lod = mr.Lods[0];
        if (lod == null || lod.Sections == null || lod.HitProxyIndices == null || lod.HitProxyIndices.Count < 3)
            return false;

        Matrix w = mp.Transform;
        bool exported = false;
        foreach (MeshSectionRenderable sec in lod.Sections)
        {
            if (sec == null || sec.HitProxyVertices == null || sec.HitProxyVertices.Count == 0 || sec.PrimitiveCount <= 0)
                continue;

            int vc = sec.HitProxyVertices.Count;
            for (int i = 0; i < vc; i++)
            {
                Vector3 p = Vector3.TransformCoordinate(sec.HitProxyVertices[i], w);
                sw.Write("v ");
                sw.Write(p.X.ToString("F4", inv));
                sw.Write(' ');
                sw.Write(p.Y.ToString("F4", inv));
                sw.Write(' ');
                sw.WriteLine(p.Z.ToString("F4", inv));
            }

            for (int i = 0; i < sec.PrimitiveCount; i++)
            {
                int baseIdx = sec.StartIndex + (i * 3);
                if (baseIdx + 2 >= lod.HitProxyIndices.Count) break;
                int i0 = lod.HitProxyIndices[baseIdx];
                int i1 = lod.HitProxyIndices[baseIdx + 1];
                int i2 = lod.HitProxyIndices[baseIdx + 2];
                if (i0 < 0 || i0 >= vc || i1 < 0 || i1 >= vc || i2 < 0 || i2 >= vc) continue;
                sw.Write("f ");
                sw.Write(vBase + i0);
                sw.Write(' ');
                sw.Write(vBase + i1);
                sw.Write(' ');
                sw.WriteLine(vBase + i2);
                triCount++;
            }

            vBase += vc;
            exported = true;
        }
        return exported;
    }

    public static ExportStats ExportCurrentLevel(LevelEditorScreen screen, string outputObjPath)
    {
        if (screen == null)
            throw new InvalidOperationException("当前没有打开任何关卡视口，请先在 Frosty 中打开一张地图！");

        IReadOnlyList<RenderProxy> proxies = screen.RenderProxies;
        if (proxies == null || proxies.Count == 0)
            throw new InvalidOperationException("当前关卡还没有加载任何地形或实体。");

        ExportStats stats = new();
        CultureInfo inv = CultureInfo.InvariantCulture;

        var staticProxies = new List<ModelRenderProxy>();
        var destructibleProxies = new List<ModelRenderProxy>();

        foreach (RenderProxy proxy in proxies)
        {
            if (proxy is not ModelRenderProxy mp) continue;
            Entity entity = mp.OwnerEntity;
            if (entity == null || !entity.IsVisible) continue;

            string fullName = GetFullEntityName(entity);
            if (entity is ClothEntity || entity is DebrisCluster || ShouldSkipForNavMesh(fullName))
            {
                stats.SkippedFiltered++;
                continue;
            }

            if (IsDestructibleEntity(entity, mp, fullName))
                destructibleProxies.Add(mp);
            else
                staticProxies.Add(mp);
        }

        using var fs = new FileStream(outputObjPath, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
        using var sw = new StreamWriter(fs, Encoding.ASCII, 1 << 20);

        sw.WriteLine("# BF1 Pro Bot Layered Scene OBJ (Terrain + StaticSolid + Destructible)");
        sw.WriteLine("# Coordinate system: Native Frostbite World (X, Y, Z), Y-Up, Meters");

        long vBase = 1;

        // 1. 地形
        sw.WriteLine("g Terrain");
        foreach (RenderProxy proxy in proxies)
        {
            if (proxy is not TerrainRenderProxy terrainProxy) continue;
            TerrainChunkRenderable chunk = terrainProxy.RenderData;
            if (chunk == null || chunk.TerrainVertices == null || chunk.TerrainVertices.Count == 0 ||
                chunk.TerrainIndices == null || chunk.TerrainIndices.Count < 3) continue;

            Matrix world = terrainProxy.Transform;
            int vCount = chunk.TerrainVertices.Count;
            for (int i = 0; i < vCount; i++)
            {
                Vector3 p = Vector3.TransformCoordinate(chunk.TerrainVertices[i].Position, world);
                sw.Write("v ");
                sw.Write(p.X.ToString("F4", inv));
                sw.Write(' ');
                sw.Write(p.Y.ToString("F4", inv));
                sw.Write(' ');
                sw.WriteLine(p.Z.ToString("F4", inv));
            }

            int idxCount = chunk.TerrainIndices.Count;
            for (int i = 0; i + 2 < idxCount; i += 3)
            {
                long a = vBase + chunk.TerrainIndices[i];
                long b = vBase + chunk.TerrainIndices[i + 1];
                long c = vBase + chunk.TerrainIndices[i + 2];
                sw.Write("f ");
                sw.Write(a);
                sw.Write(' ');
                sw.Write(b);
                sw.Write(' ');
                sw.WriteLine(c);
                stats.TerrainTriangles++;
            }

            vBase += vCount;
            stats.TerrainChunks++;
        }

        // 2. 不可破坏静态建筑与地形固着物
        sw.WriteLine("g StaticSolid");
        foreach (ModelRenderProxy mp in staticProxies)
        {
            if (WriteModelProxy(mp, sw, inv, ref vBase, ref stats.StaticTriangles))
                stats.StaticMeshes++;
        }

        // 3. 可破坏围栏、家具、箱子、沙袋、砖墙、障碍物
        sw.WriteLine("g Destructible");
        foreach (ModelRenderProxy mp in destructibleProxies)
        {
            if (WriteModelProxy(mp, sw, inv, ref vBase, ref stats.DestructibleTriangles))
                stats.DestructibleMeshes++;
        }

        sw.Flush();
        return stats;
    }
}
