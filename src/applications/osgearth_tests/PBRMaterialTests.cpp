/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */
#include <osgEarth/catch.hpp>
#include <osgEarth/PBRMaterial>
#include <osgEarth/ImageUtils>
#include <osgEarth/JsonUtils>
#include <osgEarth/Lighting>
#include <osgEarth/ShaderLoader>
#include <osgEarth/Shaders>
#include <osgDB/ConvertBase64>
#include <osgDB/FileNameUtils>
#include <fstream>
#include "ChonkTestUtils.h"

using namespace osgEarth;

namespace osgEarth { namespace Tests { extern std::string executablePath; } }

namespace
{
    // Create a constant linear texture; RGB exercises packed formats without an alpha channel.
    osg::ref_ptr<osg::Image> image(const osg::Vec4& color, GLenum format = GL_RGBA)
    {
        osg::ref_ptr<osg::Image> result = new osg::Image();
        result->allocateImage(2, 2, 1, format, GL_UNSIGNED_BYTE);
        for (unsigned y = 0; y < 2; ++y)
            for (unsigned x = 0; x < 2; ++x) result->setColor(color, x, y);
        return result;
    }

    osg::Vec4 pixel(osg::Texture* texture)
    {
        REQUIRE(texture != nullptr);
        REQUIRE(texture->getImage(0) != nullptr);
        osg::Vec4 value;
        ImageUtils::PixelReader(texture->getImage(0))(value, 0, 0);
        return value;
    }

    struct GeometryVisitor : osg::NodeVisitor
    {
        std::vector<osg::ref_ptr<osg::Geometry>> geometries;
        GeometryVisitor() : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN) { }
        void apply(osg::Geometry& geometry) override { geometries.push_back(&geometry); }
    };

    struct GLTFFixture
    {
        Util::Json::Value json;
        std::string path = Util::getTempName("pbr-material-", ".png");
        // Every loaded model, kept alive so tests can walk from a geometry up through its parents.
        std::vector<osg::ref_ptr<osg::Node>> roots;

        GLTFFixture()
        {
            REQUIRE(osgDB::writeImageFile(*image(osg::Vec4(64/255.0f,128/255.0f,192/255.0f,1)), path));
            const float positions[] = { -2,-2,0, 2,-2,0, 0,2,0 };
            const unsigned short indices[] = { 0,1,2 };
            std::string data(reinterpret_cast<const char*>(positions), sizeof(positions));
            data.append(reinterpret_cast<const char*>(indices), sizeof(indices));
            std::string encoded;
            osgDB::Base64encoder().encode(data.data(), static_cast<int>(data.size()), encoded);
            encoded.erase(std::remove(encoded.begin(), encoded.end(), '\n'), encoded.end());
            encoded.erase(std::remove(encoded.begin(), encoded.end(), '\r'), encoded.end());
            const std::string document = R"({
                "asset":{"version":"2.0"},
                "buffers":[{"byteLength":42}],
                "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},
                    {"buffer":0,"byteOffset":36,"byteLength":6}],
                "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",
                    "min":[-2,-2,0],"max":[2,2,0]},
                    {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],
                "images":[{}], "samplers":[{"wrapS":10497,"wrapT":33071}],
                "textures":[{"source":0,"sampler":0}],
                "materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0},
                    "metallicRoughnessTexture":{"index":0},"roughnessFactor":0.5,"metallicFactor":0.25},
                    "normalTexture":{"index":0,"scale":0.7},"occlusionTexture":{"index":0,"strength":0.6}}],
                "meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1,"material":0},
                    {"attributes":{"POSITION":0},"indices":1,"material":0}]}],
                "nodes":[{"mesh":0}], "scenes":[{"nodes":[0]}], "scene":0
            })";
            REQUIRE(Util::Json::Reader().parse(document, json));
            json["buffers"][0u]["uri"] = "data:application/octet-stream;base64," + encoded;
            json["images"][0u]["uri"] = osgDB::convertFileNameToUnixStyle(path);
        }

        ~GLTFFixture() { std::remove(path.c_str()); }

        std::vector<osg::ref_ptr<osg::Geometry>> load(const std::string& options = "")
        {
            auto* reader = osgDB::Registry::instance()->getReaderWriterForExtension("gltf");
            REQUIRE(reader != nullptr);
            std::istringstream stream(Util::Json::FastWriter().write(json));
            osg::ref_ptr<osgDB::Options> readOptions = new osgDB::Options("gltfZUp " + options);
            auto result = reader->readNode(stream, readOptions);
            INFO(result.message());
            REQUIRE(result.validNode());
            roots.push_back(result.getNode());
            GeometryVisitor visitor;
            result.getNode()->accept(visitor);
            REQUIRE(visitor.geometries.size() == 2);
            return visitor.geometries;
        }
    };

    PBRTexture* material(osg::Geometry* geometry)
    {
        auto* result = dynamic_cast<PBRTexture*>(geometry->getStateSet()->getTextureAttribute(0, osg::StateAttribute::TEXTURE));
        REQUIRE(result != nullptr);
        return result;
    }

    //! The Texture2D a loaded primitive binds on a texture unit; null when the unit is empty.
    osg::Texture2D* textureOnUnit(osg::Geometry* geometry, unsigned unit)
    {
        return dynamic_cast<osg::Texture2D*>(geometry->getStateSet()->getTextureAttribute(unit, osg::StateAttribute::TEXTURE));
    }

    //! The Chonk extended material slot a texture is tagged with; -1 when it has none.
    int extendedSlot(const osg::Texture* texture)
    {
        int slot = -1;
        texture->getUserValue(CHONK_HINT_EXTENDED_MATERIAL_SLOT, slot);
        return slot;
    }

    //! Adds textures 1 and 2 on the fixture's image: 1 with a new sampler (S mirrors, T clamps), 2 with none (both
    //! repeat). Their wrap modes tell which texture a map was built from, and keep them apart from the fixture's
    //! own maps, which Chonk would otherwise merge into one arena texture (same image and sampler).
    void addSensorSources(GLTFFixture& fixture)
    {
        Util::Json::Value mirrored(Util::Json::objectValue);
        mirrored["wrapS"] = 33648;
        mirrored["wrapT"] = 33071;
        fixture.json["samplers"].append(mirrored);
        Util::Json::Value clamped(Util::Json::objectValue);
        clamped["source"] = 0;
        clamped["sampler"] = 1;
        Util::Json::Value repeated(Util::Json::objectValue);
        repeated["source"] = 0;
        fixture.json["textures"].append(clamped);
        fixture.json["textures"].append(repeated);
    }

    //! The nearest StateSet at or above a loaded node that names the given define; null when none does. The
    //! model must still be alive (GLTFFixture keeps it), since this follows each node's first parent.
    osg::StateSet* stateWithDefine(osg::Node* node, const std::string& define)
    {
        for (; node; node = node->getNumParents() > 0 ? node->getParent(0) : nullptr)
            if (node->getStateSet() && node->getStateSet()->getDefinePair(define))
                return node->getStateSet();
        return nullptr;
    }

    //! The nearest StateSet at or above a loaded node that holds the standard PBR program: a glTF model's content
    //! state. (A primitive's own state may hold another program, such as an alpha discard.)
    osg::StateSet* stateWithProgram(osg::Node* node)
    {
        for (; node; node = node->getNumParents() > 0 ? node->getParent(0) : nullptr)
            if (node->getStateSet() &&
                node->getStateSet()->getAttribute(osg::StateAttribute::PROGRAM) == PBRTexture::getOrCreateProgram())
                return node->getStateSet();
        return nullptr;
    }
}

// Preparation must participate in the loader cache key and publish a reusable prepared material.
TEST_CASE("glTF prepares material textures before sharing them", "[pbr][materialprepare]")
{
    GLTFFixture fixture;
    auto plain = fixture.load();
    auto ready = fixture.load("gltfPrepareTextures");
    auto shared = fixture.load("gltfPrepareTextures");
    REQUIRE_FALSE(material(plain.front())->albedo->getImage(0)->isCompressed());
    REQUIRE(material(ready.front())->albedo->getImage(0)->isCompressed());
    CHECK(material(ready.front())->albedo->getImage(0)->getNumMipmapLevels() == 2);
    CHECK(material(ready.front()) == material(shared.front()));
    CHECK(material(plain.front()) != material(ready.front()));
    // Different factors prevent material sharing, but should still reuse the prepared image.
    fixture.json["materials"][0u]["pbrMetallicRoughness"]["roughnessFactor"] = 0.7;
    auto different = fixture.load("gltfPrepareTextures");
    CHECK(material(different.front()) != material(ready.front()));
    CHECK(material(different.front())->albedo->getImage(0) == material(ready.front())->albedo->getImage(0));
}

TEST_CASE("PBR materials prefer supplied images and produce valid defaults", "[pbr]")
{
    PBRMaterial description;
    description.colorImage = image(osg::Vec4(.2f,.4f,.6f,.8f));
    REQUIRE(description.isSimple());
    description.normalImage = image(osg::Vec4(.5f,.5f,1,1));
    REQUIRE_FALSE(description.isSimple());
    description.color() = URI("missing-pbr-color.png");
    description.normal() = URI("missing-pbr-normal.png");
    PBRTexture texture;
    REQUIRE(texture.load(description).isOK());
    REQUIRE(texture.normal->getImage(0) == description.normalImage);
    REQUIRE(std::abs((pixel(texture.albedo).a()) - (.8f)) <= (1/255.0f));
    auto dram = pixel(texture.pbr);
    REQUIRE(dram.r() == 0.0f);
    REQUIRE(std::abs((dram.g()) - (.5f)) <= (1/255.0f));
    REQUIRE(dram.b() == 1.0f);
    REQUIRE(dram.a() == 0.0f);
    REQUIRE(texture.load(PBRMaterial()).isOK());
    REQUIRE(pixel(texture.normal).b() == 1.0f);
}

TEST_CASE("glTF converts channels and factors to shared PBR materials", "[pbr][gltf]")
{
    GLTFFixture fixture;
    auto geometries = fixture.load();
    auto* texture = material(geometries[0]);
    REQUIRE(material(geometries[1]) == texture);
    REQUIRE(geometries[0]->getStateSet()->getUniform("oe_gltf_pbr_flags") == nullptr);
    // No VirtualProgram at all also satisfies "no glTF-specific shaders on the geometry".
    if (auto* vp = VirtualProgram::get(geometries[0]->getStateSet()))
    {
        VirtualProgram::ShaderMap shaders;
        vp->getShaderMap(shaders);
        for (const auto& shader : shaders)
            REQUIRE(shader.second._shader->getName().find("oe_gltf_") == std::string::npos);
    }
    REQUIRE(texture->albedo->getInternalFormat() == GL_SRGB8_ALPHA8);
    REQUIRE(texture->pbr->getWrap(osg::Texture::WRAP_S) == osg::Texture::REPEAT);
    REQUIRE(pixel(texture->albedo).r() == Approx(64/255.0f));
    const auto dram = pixel(texture->pbr);
    REQUIRE(dram.r() == 0.0f);
    REQUIRE(std::abs((dram.g()) - (128/255.0f*.5f)) <= (1/255.0f));
    REQUIRE(std::abs((dram.b()) - (1+.6f*(64/255.0f-1))) <= (1/255.0f));
    REQUIRE(std::abs((dram.a()) - (192/255.0f*.25f)) <= (1/255.0f));
    osg::Vec3 expected((64/255.0f*2-1)*.7f, -(128/255.0f*2-1)*.7f, 192/255.0f*2-1);
    expected.normalize();
    auto normal = pixel(texture->normal);
    REQUIRE(std::abs((normal.r()) - (expected.x()*.5f+.5f)) <= (1/255.0f));
    REQUIRE(std::abs((normal.g()) - (expected.y()*.5f+.5f)) <= (1/255.0f));
    REQUIRE(std::abs((normal.b()) - (expected.z()*.5f+.5f)) <= (1/255.0f));

    auto again = fixture.load();
    REQUIRE(material(again[0]) == texture);
    fixture.json["materials"][0u]["pbrMetallicRoughness"]["roughnessFactor"] = .75;
    REQUIRE(material(fixture.load()[0]) != texture);

    auto skip = fixture.load("gltfSkipPBRTextures");
    REQUIRE(material(skip[0])->albedo.valid());
    REQUIRE_FALSE(material(skip[0])->normal.valid());
    REQUIRE_FALSE(material(skip[0])->pbr.valid());
}

// A material's extras.sensorTextures load as linear textures on units 5 (emat2) and 6 (emat3), tagged with Chonk's
// extended material slots 0 and 1 and shared by every primitive of the material, so Chonk rips them into the
// material's two extended maps. A missing key leaves its unit empty; gltfSkipImagery loads none.
TEST_CASE("glTF sensor textures load as Chonk extended material textures", "[pbr][gltf]")
{
    GLTFFixture fixture;
    auto plain = fixture.load();
    REQUIRE(textureOnUnit(plain[0], 5) == nullptr);
    REQUIRE(textureOnUnit(plain[0], 6) == nullptr);

    addSensorSources(fixture);
    // sensorTextures as the only extras member: Config's JSON parser makes it the root rather than a child.
    auto& extras = fixture.json["materials"][0u]["extras"];
    extras["sensorTextures"]["emat2"]["index"] = 1;
    extras["sensorTextures"]["emat3"]["index"] = 2;
    auto both = fixture.load();
    auto* slot0 = textureOnUnit(both[0], 5);
    auto* slot1 = textureOnUnit(both[0], 6);
    REQUIRE(slot0 != nullptr);
    REQUIRE(slot1 != nullptr);
    CHECK(extendedSlot(slot0) == 0);
    CHECK(extendedSlot(slot1) == 1);
    CHECK(slot0->getWrap(osg::Texture::WRAP_S) == osg::Texture::MIRROR);
    CHECK(slot0->getWrap(osg::Texture::WRAP_T) == osg::Texture::CLAMP_TO_EDGE);
    CHECK(slot1->getWrap(osg::Texture::WRAP_T) == osg::Texture::REPEAT);
    // Weights, not color: each keeps its image's linear format, though the base color samples the same image as sRGB.
    REQUIRE(material(both[0])->albedo->getInternalFormat() == GL_SRGB8_ALPHA8);
    CHECK(slot0->getInternalFormat() != GL_SRGB8_ALPHA8);
    CHECK(slot0->getInternalFormat() == slot0->getImage()->getInternalTextureFormat());
    CHECK(slot1->getInternalFormat() == slot1->getImage()->getInternalTextureFormat());
    // Chonk's texture arena deduplicates by pointer, so primitives of one material must share the objects.
    CHECK(textureOnUnit(both[1], 5) == slot0);
    CHECK(textureOnUnit(both[1], 6) == slot1);

    osg::ref_ptr<TextureArena> textures = new TextureArena();
    ChonkFactory factory(textures.get());
    auto chonk = factory.getOrCreateChonk(both[0].get());
    REQUIRE(chonk);
    const ChonkMaterial* ripped = nullptr;
    for (const auto& candidate : chonk->_materials)
        if (candidate && candidate->textures[0] >= 0) ripped = candidate.get();
    REQUIRE(ripped != nullptr);
    // Material texture order: albedo, normal, pbr, material1 (slot 0), material2 (slot 1).
    REQUIRE(ripped->textures[3] >= 0);
    REQUIRE(ripped->textures[4] >= 0);
    CHECK(textures->find(unsigned(ripped->textures[3]))->osgTexture() == slot0);
    CHECK(textures->find(unsigned(ripped->textures[4]))->osgTexture() == slot1);

    // Another extras member keeps sensorTextures a child of the parsed root.
    extras["sensorTextures"].removeMember("emat2");
    extras["author"] = "test";
    auto only = fixture.load();
    CHECK(textureOnUnit(only[0], 5) == nullptr);
    REQUIRE(textureOnUnit(only[0], 6) != nullptr);
    CHECK(extendedSlot(textureOnUnit(only[0], 6)) == 1);

    auto skipped = fixture.load("gltfSkipImagery");
    CHECK(textureOnUnit(skipped[0], 6) == nullptr);
}

// A sensor texture whose index names no texture, or whose image cannot be read, leaves its unit empty; the model
// still loads with its other maps.
TEST_CASE("glTF sensor textures that cannot load leave their units empty", "[pbr][gltf]")
{
    GLTFFixture fixture;
    Util::Json::Value missing(Util::Json::objectValue);
    missing["uri"] = osgDB::convertFileNameToUnixStyle(fixture.path + ".missing.png");
    fixture.json["images"].append(missing);
    Util::Json::Value unreadable(Util::Json::objectValue);
    unreadable["source"] = 1;
    fixture.json["textures"].append(unreadable);
    auto& sensors = fixture.json["materials"][0u]["extras"]["sensorTextures"];
    sensors["emat2"]["index"] = 7;
    sensors["emat3"]["index"] = 1;
    auto geometries = fixture.load();
    CHECK(textureOnUnit(geometries[0], 5) == nullptr);
    CHECK(textureOnUnit(geometries[0], 6) == nullptr);
    CHECK(material(geometries[0])->albedo.valid());
}

TEST_CASE("glTF factor-only and plain materials preserve their defaults", "[pbr][gltf]")
{
    GLTFFixture fixture;
    auto& source = fixture.json["materials"][0u];
    source = Util::Json::Value(Util::Json::objectValue);
    source["pbrMetallicRoughness"]["metallicFactor"] = .25;
    source["pbrMetallicRoughness"]["roughnessFactor"] = .75;
    auto geometries = fixture.load();
    auto* texture = material(geometries[0]);
    REQUIRE(pixel(texture->albedo) == osg::Vec4(1,1,1,1));
    REQUIRE_FALSE(texture->normal.valid());
    REQUIRE(std::abs((pixel(texture->pbr).g()) - (.75f)) <= (1/255.0f));
    REQUIRE(std::abs((pixel(texture->pbr).a()) - (.25f)) <= (1/255.0f));
    source = Util::Json::Value(Util::Json::objectValue);
    auto plain = fixture.load();
    REQUIRE_FALSE(material(plain[0])->pbr.valid());
}

// KHR_materials_unlit keeps base color and alpha mode only, turns lighting off for its
// primitives, and needs no normals; lit materials stay lit with every map. A model that is
// entirely unlit turns lighting off once in its shared content state; a mixed one does it
// per unlit primitive. Models share their content state.
TEST_CASE("glTF unlit materials bind base color only and disable lighting", "[pbr][gltf]")
{
    GLTFFixture fixture;
    auto lit = fixture.load();
    auto skipped = fixture.load("gltfSkipPBRTextures");
    const Util::Json::Value litMaterial = fixture.json["materials"][0u];
    auto& source = fixture.json["materials"][0u];
    source["extensions"]["KHR_materials_unlit"] = Util::Json::Value(Util::Json::objectValue);
    source["alphaMode"] = "BLEND";
    source["doubleSided"] = true;
    fixture.json["extensionsUsed"].append("KHR_materials_unlit");
    fixture.json["extensionsRequired"].append("KHR_materials_unlit");
    auto unlit = fixture.load();
    auto ignored = fixture.load("gltfIgnoreUnlit");
    auto ignoredNoNormals = fixture.load("gltfIgnoreUnlit gltfSkipNormals");

    REQUIRE(stateWithDefine(lit[0], OE_LIGHTING_DEFINE) == nullptr);
    REQUIRE(lit[0]->getNormalArray() != nullptr);
    REQUIRE(material(lit[0])->normal.valid());
    REQUIRE(material(lit[0])->pbr.valid());

    auto* state = unlit[0]->getStateSet();
    REQUIRE(state->getDefinePair(OE_LIGHTING_DEFINE) == nullptr);
    auto* contentState = stateWithDefine(unlit[0], OE_LIGHTING_DEFINE);
    REQUIRE(contentState == stateWithProgram(unlit[0]));
    const auto* lighting = contentState->getDefinePair(OE_LIGHTING_DEFINE);
    REQUIRE((lighting->second & osg::StateAttribute::ON) == 0);
    REQUIRE(unlit[0]->getNormalArray() == nullptr);
    // gltfIgnoreUnlit lights the material and generates its missing normals; gltfSkipNormals still wins.
    REQUIRE(stateWithDefine(ignored[0], OE_LIGHTING_DEFINE) == nullptr);
    REQUIRE(stateWithProgram(ignored[0]) == stateWithProgram(lit[0]));
    REQUIRE(ignored[0]->getNormalArray() != nullptr);
    REQUIRE(ignored[0]->getNormalBinding() == osg::Array::BIND_PER_VERTEX);
    REQUIRE(ignored[0]->getNormalArray()->getNumElements() == ignored[0]->getVertexArray()->getNumElements());
    REQUIRE(material(ignored[0])->normal.valid());
    REQUIRE(ignoredNoNormals[0]->getNormalArray() == nullptr);
    REQUIRE(stateWithProgram(lit[0]) != nullptr);
    REQUIRE(stateWithProgram(lit[0]) == stateWithProgram(skipped[0]));
    REQUIRE(stateWithProgram(lit[0]) != contentState);

    auto* texture = material(unlit[0]);
    REQUIRE(material(unlit[1]) == texture);
    REQUIRE(texture != material(lit[0]));
    REQUIRE(texture->albedo->getInternalFormat() == GL_SRGB8_ALPHA8);
    REQUIRE(pixel(texture->albedo).r() == Approx(64/255.0f));
    REQUIRE_FALSE(texture->normal.valid());
    REQUIRE_FALSE(texture->pbr.valid());
    REQUIRE_FALSE(texture->occlusion.valid());
    // Default flags are inherited from the shared content state, not set on the primitive.
    int flags = -1;
    REQUIRE(state->getUniform("oe_pbr_texture_flags") == nullptr);
    REQUIRE(contentState->getUniform("oe_pbr_texture_flags")->get(flags));
    REQUIRE(flags == 0);
    REQUIRE(material(lit[0])->normal.valid());
    REQUIRE(lit[0]->getStateSet()->getUniform("oe_pbr_texture_flags")->get(flags));
    REQUIRE(flags != 0);
    // Outside the reader, install() sets even default values explicitly, so a default material below another
    // material doesn't inherit that material's values.
    osg::ref_ptr<osg::StateSet> standalone = new osg::StateSet();
    texture->install(standalone.get());
    REQUIRE(standalone->getUniform("oe_pbr_texture_flags")->get(flags));
    REQUIRE(flags == 0);
    REQUIRE(standalone->getUniform("oe_pbr_texture_layoutAndFactors") != nullptr);
    // Base color alone is the same texture gltfSkipPBRTextures builds, so they share when their alpha modes agree.
    // The earlier load's material was OPAQUE, which drops the base color's alpha, so it has a texture of its own.
    REQUIRE(texture == material(fixture.load("gltfSkipPBRTextures")[0]));
    REQUIRE(texture != material(skipped[0]));

    REQUIRE(state->getMode(GL_BLEND) == osg::StateAttribute::ON);
    REQUIRE(state->getRenderingHint() == osg::StateSet::TRANSPARENT_BIN);
    REQUIRE(state->getMode(GL_CULL_FACE) == osg::StateAttribute::OFF);

    fixture.json["materials"].append(litMaterial);
    fixture.json["meshes"][0u]["primitives"][1u]["material"] = 1;
    auto mixed = fixture.load();
    REQUIRE(stateWithDefine(mixed[0], OE_LIGHTING_DEFINE) == mixed[0]->getStateSet());
    REQUIRE(stateWithDefine(mixed[1], OE_LIGHTING_DEFINE) == nullptr);
    REQUIRE(stateWithProgram(mixed[0]) == stateWithProgram(lit[0]));
}

TEST_CASE("glTF embedded images remain local to each loaded model", "[pbr][gltf]")
{
    GLTFFixture fixture;
    std::ifstream input(fixture.path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    std::string encoded;
    osgDB::Base64encoder().encode(bytes.data(), static_cast<int>(bytes.size()), encoded);
    encoded.erase(std::remove(encoded.begin(), encoded.end(), '\n'), encoded.end());
    encoded.erase(std::remove(encoded.begin(), encoded.end(), '\r'), encoded.end());
    fixture.json["images"][0u]["uri"] = "data:image/png;base64," + encoded;
    auto a = fixture.load();
    auto b = fixture.load();
    REQUIRE(material(a[0]) == material(a[1]));
    REQUIRE(material(a[0]) != material(b[0]));
    REQUIRE(pixel(material(a[0])->pbr) == pixel(material(b[0])->pbr));
}

TEST_CASE("ShaderGenerator retains PBR descriptors and stable component bindings", "[pbr]")
{
    GLTFFixture fixture;
    auto loaded = fixture.load();
    auto geometry = ChonkTest::mesh();
    geometry->setUserValue(SHADERGEN_HINT_LINEAR_COLOR, true);
    geometry->getOrCreateStateSet()->setTextureAttributeAndModes(0, material(loaded[0]));
    auto* texture = material(geometry);
    osg::ref_ptr<osg::StateSet> original = geometry->getStateSet();
    osg::ref_ptr<osg::Texture2D> unrelated = new osg::Texture2D(image(osg::Vec4(1,1,1,1)));
    original->setTextureAttributeAndModes(1, unrelated);
    ShaderGenerator().run(geometry);
    auto* generated = geometry->getStateSet();
    REQUIRE(generated != original.get());
    REQUIRE(material(geometry) == texture);
    REQUIRE(generated->getTextureAttribute(1, osg::StateAttribute::TEXTURE) == unrelated);
    REQUIRE(original->getUniform("oe_sg_pbr_0_0") == nullptr);
    int first = -1;
    REQUIRE(generated->getUniform("oe_sg_pbr_0_0")->get(first));
    REQUIRE(first > 1);
    REQUIRE(generated->getTextureAttribute(first, osg::StateAttribute::TEXTURE) == texture->albedo);
    ShaderGenerator().run(geometry);
    int second = -1;
    REQUIRE(geometry->getStateSet()->getUniform("oe_sg_pbr_0_0")->get(second));
    REQUIRE(second == first);
    osg::ref_ptr<TextureArena> arena = new TextureArena();
    ChonkFactory factory(arena);
    auto chonk = factory.getOrCreateChonk(geometry);
    REQUIRE(chonk);
    auto chonkMaterial = arena->getMaterialArena()->find(chonk->_vbo_store.front().material_index);
    REQUIRE(chonkMaterial);
    REQUIRE(chonkMaterial->textures[2] >= 0);
    REQUIRE(chonkMaterial->textures[0] >= 0);
    REQUIRE(chonkMaterial->textures[1] >= 0);
    REQUIRE(chonk->_vbo_store.front().color_is_linear == 1);
}

TEST_CASE("PBR rendering uses ordinary and Chonk shaders", "[pbr][gpu]")
{
    // Chonk retains shared GL objects across viewer lifetimes. Use a fresh
    // process so this comparison does not reuse a prior GPU test's context ID.
    const auto& executable = osgEarth::Tests::executablePath;
#ifdef _WIN32
    const std::string command = "\"\"" + executable + "\" \"[.pbr-render-worker]\"\"";
#else
    std::string quoted = "'";
    for (char c : executable) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    const std::string command = quoted + "' '[.pbr-render-worker]'";
#endif
    REQUIRE(std::system(command.c_str()) == 0);
}

TEST_CASE("PBR material rendering comparison", "[.pbr-render-worker]")
{
    ChonkTest::Renderer renderer;
    REQUIRE(renderer.initialize());
    GLTFFixture fixture;
    auto loaded = fixture.load();
    auto geometry = ChonkTest::mesh();
    geometry->setUserValue(SHADERGEN_HINT_LINEAR_COLOR, true);
    geometry->getOrCreateStateSet()->setTextureAttributeAndModes(0, material(loaded[0]));
    ShaderGenerator().run(geometry);
    auto* rootVP = VirtualProgram::getOrCreate(renderer.root->getOrCreateStateSet());
    Util::Shaders shaders;
    shaders.load(rootVP, shaders.PBR);
    const std::string declarations = R"(
        struct OE_PBR { float displacement, roughness, ao, metal; } oe_pbr;
        in vec3 vp_Normal;
    )";
    renderer.viewer.getCamera()->setViewMatrixAsLookAt(osg::Vec3d(0,0,5), osg::Vec3d(), osg::Vec3d(0,1,0));
    osg::ref_ptr<ChonkDrawable> drawable;
    if (Capabilities::get().supportsNVGL())
    {
        auto chonk = renderer.factory->getOrCreateChonk(geometry);
        REQUIRE(chonk);
        drawable = new ChonkDrawable();
        drawable->add(chonk, osg::Matrixf());
    }
    auto dram = pixel(material(loaded[0])->pbr);
    auto n = pixel(material(loaded[0])->normal);
    osg::Vec3 normal(n.r()*2-1, n.g()*2-1, n.b()*2-1);
    normal.normalize();
    auto decode = [](float c) { return c <= .04045f ? c/12.92f : std::pow((c+.055f)/1.055f,2.4f); };
    auto encode = [](float c) { return c <= .0031308f ? c*12.92f : 1.055f*std::pow(c,1/2.4f)-.055f; };
    std::vector<osg::Vec4> expected = {
        osg::Vec4(dram.g(),dram.b(),dram.a(),1),
        osg::Vec4(encode(decode(64/255.0f)*.2f), encode(decode(128/255.0f)*.6f), 192/255.0f, 1),
        osg::Vec4(normal.x()*.5f+.5f, normal.y()*.5f+.5f, normal.z()*.5f+.5f, 1) };
    const std::vector<std::string> bodies = {
        "c = vec4(oe_pbr.roughness, oe_pbr.ao, oe_pbr.metal, 1);",
        "", "c = vec4(normalize(vp_Normal)*.5+.5,1);" };
    for (unsigned mode = 0; mode < bodies.size(); ++mode)
    {
        INFO("Diagnostic mode: " << mode);
        rootVP->setFunction("pbr_test_values", declarations +
            "void pbr_test_values(inout vec4 c) { " + bodies[mode] + " }",
            VirtualProgram::LOCATION_FRAGMENT_LIGHTING);
        renderer.setScene(geometry);
        renderer.frame(); renderer.frame();
        auto ordinary = renderer.pixels()->getColor(128,128);
        for (unsigned c = 0; c < 3; ++c)
            REQUIRE(std::abs((ordinary[c]) - (expected[mode][c])) <= (3/255.0f));
        REQUIRE(glGetError() == GL_NO_ERROR);
        if (drawable)
        {
            renderer.setScene(drawable);
            renderer.frame(); renderer.frame();
            auto packed = renderer.pixels()->getColor(128,128);
            for (unsigned c = 0; c < 3; ++c)
                REQUIRE(std::abs((packed[c]) - (ordinary[c])) <= (3/255.0f));
            REQUIRE(glGetError() == GL_NO_ERROR);
        }
    }
}


// Verify public configuration names, round trips, and packed-image ownership without repacking.
TEST_CASE("VRV PBR configuration preserves packing and supplied images", "[pbr][vrv]")
{
    for (const auto& name : { "mtl_gls_ao", "MTL_GLS_AO", "vrv", "VRV" })
    {
        Config config("material");
        config.set("layout", name);
        config.set("packed", "surface_MTL_GLS_AO.dds");
        config.set("roughness_factor", 0.5f);
        config.set("metallic_factor", 0.25f);
        config.set("occlusion_strength", 0.75f);
        PBRMaterial source(config);
        REQUIRE(source.layout() == PBRMaterial::MTL_GLS_AO);
        REQUIRE_FALSE(source.isSimple());
        REQUIRE(source.getConfig().value("layout") == "mtl_gls_ao");
        PBRMaterial restored(source.getConfig());
        REQUIRE(restored.layout() == source.layout());
        REQUIRE(restored.packed()->base() == source.packed()->base());
        REQUIRE(restored.roughnessFactor() == source.roughnessFactor());
        REQUIRE(restored.metallicFactor() == source.metallicFactor());
        REQUIRE(restored.occlusionStrength() == source.occlusionStrength());

        // A compressed image with two extra mip levels must reach the GPU unchanged.
        source.packedImage = new osg::Image();
        source.packedImage->setImage(4, 4, 1, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
            GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GL_UNSIGNED_BYTE, new unsigned char[48](), osg::Image::USE_NEW_DELETE);
        source.packedImage->setMipmapLevels(osg::Image::MipmapDataType{ 16, 32 });
        source.aoImage = image(osg::Vec4(.2f, .4f, .6f, 1));
        source.roughness() = URI("unused-missing-roughness.png");
        source.metal() = URI("unused-missing-metal.png");
        source.displacement() = URI("unused-missing-height.png");
        PBRTexture loaded;
        REQUIRE(loaded.load(source).isOK());
        REQUIRE(loaded.pbr->getImage(0) == source.packedImage);
        REQUIRE(loaded.pbr->getImage(0)->isCompressed());
        REQUIRE(loaded.pbr->getImage(0)->getNumMipmapLevels() == 3);
        REQUIRE(loaded.occlusion->getImage(0) == source.aoImage);
        REQUIRE(loaded.layoutAndFactors == osg::Vec4(PBRMaterial::MTL_GLS_AO, .5f, .75f, .25f));
    }
    for (const auto layout : { PBRMaterial::DRAM, PBRMaterial::ORM, PBRMaterial::RM })
    {
        PBRMaterial source;
        source.layout() = layout;
        REQUIRE(PBRMaterial(source.getConfig()).layout() == layout);
    }
}

// Run all three rendering paths in a fresh process to isolate shared GL object lifetimes.
TEST_CASE("VRV and existing PBR layouts render consistently", "[pbr][vrv][gpu]")
{
    const auto& executable = osgEarth::Tests::executablePath;
#ifdef _WIN32
    const std::string command = "\"\"" + executable + "\" \"[.pbr-vrv-worker]\"\"";
#else
    std::string quoted = "'";
    for (char c : executable) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    const std::string command = quoted + "' '[.pbr-vrv-worker]'";
#endif
    REQUIRE(std::system(command.c_str()) == 0);
}

// Read back decoded material values, including gloss inversion, missing maps, and separate AO.
TEST_CASE("Packed PBR GPU channel decoding", "[.pbr-vrv-worker]")
{
    ChonkTest::Renderer renderer;
    REQUIRE(renderer.initialize());
    renderer.viewer.getCamera()->setViewMatrixAsLookAt(osg::Vec3d(0,0,5), osg::Vec3d(), osg::Vec3d(0,1,0));
    auto* rootVP = VirtualProgram::getOrCreate(renderer.root->getOrCreateStateSet());
    Util::Shaders shaders;
    shaders.load(rootVP, shaders.PBR);
    const std::string declarations =
        "struct OE_PBR { float displacement, roughness, ao, metal; } oe_pbr;\n";

    struct Sample
    {
        PBRMaterial::Layout layout;
        osg::Vec4 packed;
        osg::Vec4 expected; // decoded DRAM before factors
        bool hasMap = true;
        bool separateAO = false;
        bool rgb = false;
    };
    // Asymmetric, exactly representable UNORM values expose accidental channel swaps.
    const float a = 51/255.0f, b = 102/255.0f, c = 204/255.0f;
    const std::vector<Sample> samples = {
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(a,b,c,1), osg::Vec4(0,1-b,c,a), true, false, true },
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(a,0,c,0), osg::Vec4(0,1,c,a) },
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(a,1,c,0), osg::Vec4(0,0,c,a) },
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(a,b,c,1), osg::Vec4(0,1-b,a,a), true, true },
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(), osg::Vec4(0,1,1,1), false },
        { PBRMaterial::MTL_GLS_AO, osg::Vec4(), osg::Vec4(0,1,a,1), false, true },
        { PBRMaterial::ORM, osg::Vec4(a,b,c,1), osg::Vec4(0,b,a,c) },
        { PBRMaterial::RM, osg::Vec4(a,b,c,1), osg::Vec4(0,b,1,c) },
        { PBRMaterial::DRAM, osg::Vec4(a,b,c,a), osg::Vec4(a,b,c,a) },
        { PBRMaterial::ORM, osg::Vec4(), osg::Vec4(0,1,1,1), false },
        { PBRMaterial::RM, osg::Vec4(), osg::Vec4(0,1,1,1), false }
    };
    unsigned sampleIndex = 0;
    for (const auto& sample : samples)
    {
        INFO("Sample: " << sampleIndex++);
        PBRMaterial description;
        description.layout() = sample.layout;
        description.roughnessFactor() = .5f;
        description.metallicFactor() = .25f;
        description.occlusionStrength() = .75f;
        if (sample.hasMap) description.packedImage = image(sample.packed, sample.rgb ? GL_RGB : GL_RGBA);
        if (sample.separateAO) description.aoImage = image(osg::Vec4(a,1,1,1));
        osg::ref_ptr<PBRTexture> texture = new PBRTexture();
        REQUIRE(texture->load(description).isOK());
        // Alpha in a packed map (including zero) must never become surface opacity.
        osg::ref_ptr<osg::Geometry> generated = ChonkTest::mesh();
        generated->getOrCreateStateSet()->setTextureAttributeAndModes(0, texture);
        ShaderGenerator().run(generated);
        osg::ref_ptr<osg::Geometry> standard = ChonkTest::mesh();
        texture->install(standard->getOrCreateStateSet());
        PBRTexture::installProgram(standard->getOrCreateStateSet());
        std::vector<osg::ref_ptr<osg::Node>> paths = { standard, generated };
        if (Capabilities::get().supportsNVGL())
        {
            auto chonk = renderer.factory->getOrCreateChonk(standard);
            REQUIRE(chonk);
            REQUIRE(chonk->_materials.front()->layoutAndFactors == texture->layoutAndFactors);
            osg::ref_ptr<ChonkDrawable> drawable = new ChonkDrawable();
            drawable->add(chonk, osg::Matrixf());
            paths.emplace_back(drawable);
        }
        const osg::Vec4 expected(sample.expected.g()*.5f, 1+.75f*(sample.expected.b()-1),
            sample.expected.a()*.25f, 1);
        for (unsigned path = 0; path < paths.size(); ++path)
        {
            INFO("Rendering path (standard/generated/Chonk): " << path);
            renderer.setScene(paths[path]);
            for (unsigned mode = 0; mode < 2; ++mode)
            {
                rootVP->setFunction("pbr_vrv_values", declarations +
                    "void pbr_vrv_values(inout vec4 color) { " + (mode == 0 ?
                    "color = vec4(oe_pbr.roughness, oe_pbr.ao, oe_pbr.metal, 1);" :
                    "color = vec4(oe_pbr.displacement, color.a, 0, 1);") + " }",
                    VirtualProgram::LOCATION_FRAGMENT_LIGHTING);
                renderer.frame(); renderer.frame();
                const auto actual = renderer.pixels()->getColor(128,128);
                const auto target = mode == 0 ? expected : osg::Vec4(sample.expected.r(),1,0,1);
                for (unsigned channel = 0; channel < 3; ++channel)
                {
                    INFO("Mode: " << mode << ", channel: " << channel);
                    REQUIRE(std::abs(actual[channel] - target[channel]) <= 3/255.0f);
                }
                REQUIRE(glGetError() == GL_NO_ERROR);
            }
        }
    }
}
