# Лабораторная работа 5 Mesh Pipeline

## Результат

В существующий DirectX 12 renderer добавлен отдельный Mesh Pipeline исключительно для новой модели Datsun 280Z из папки `free-datsun-280z`. На CPU её вершины и треугольники разбиваются на meshlets с ограничениями не более 64 уникальных вершин и 126 треугольников на блок. Все исходные треугольники сохраняются. Каждый meshlet также хранит материал машины, diffuse-текстуру, цвет материала и преобразование UV. Sponza по-прежнему рисуется исходным Vertex Pipeline через `DrawIndexedInstanced`.

Mesh Shader читает meshlets из GPU-буферов, вызывает `SetMeshOutputCounts`, формирует вершины и локальные треугольники, после чего модель запускается одной командой `DispatchMesh`.

Управление:

- `K` — обычный материал или диагностическая окраска meshlets;
- `N` — вся модель или один выбранный meshlet;
- `,` и `.` — предыдущий и следующий meshlet в режиме одного блока.

Статус и статистика выводятся в заголовке окна:

Числа в заголовке относятся только к Datsun, потому что только эта модель использует Mesh Pipeline.

## Почему выбрана Datsun 280Z

Пользователь добавил модель в папку `free-datsun-280z`. Архив `Datsun_280Z.zip` содержит готовый OBJ, который извлечён в `source/Datsun_280Z.obj`; рядом создан MTL, связывающий части машины с COLOR-текстурами из папки `textures`. Для Datsun намеренно не создаются обычные vertex/index draw resources: её геометрия загружается только в `MeshPipelineSystem` и выводится только через `DispatchMesh`. Sponza, Cerberus, корень, кубы и остальные объекты продолжают использовать прежние способы отрисовки.

World matrix Datsun центрирует модель по X/Z и ставит её нижнюю точку непосредственно на верхний пол Sponza. Дополнительного смещения по высоте нет.

## Формат meshlet

CPU и HLSL используют одинаковую 64-байтную структуру:

```cpp
struct MeshletGpu
{
    uint32_t vertexOffset;
    uint32_t vertexCount;
    uint32_t primitiveOffset;
    uint32_t primitiveCount;
    uint32_t albedoSrvIndex;
    uint32_t padding0, padding1, padding2;
    XMFLOAT4 baseColor;
    XMFLOAT4 uvScaleOffset;
};
```

- `vertexOffset` — начало списка глобальных индексов вершин meshlet;
- `vertexCount` — количество уникальных вершин;
- `primitiveOffset` — начало списка локальных треугольников;
- `primitiveCount` — число треугольников.
- `albedoSrvIndex` — абсолютный слот diffuse-текстуры материала в общем SRV heap;
- `baseColor` — коэффициент `Kd` из MTL;
- `uvScaleOffset` — масштаб и смещение UV из параметров `map_Kd`.

Размер структуры теперь 64 байта. Meshlet никогда не пересекает границу submesh/material, поэтому одного набора материальных параметров достаточно для всех его треугольников.

Используются четыре GPU-буфера:

1. `SourceVertices` — исходные `MeshVertex` с позицией, нормалью и UV;
2. `Meshlets` — описания блоков;
3. `UniqueVertexIndices` — глобальные индексы используемых вершин;
4. `PackedPrimitiveIndices` — локальные индексы треугольников.

Три локальных индекса занимают по 8 бит и упаковываются в один `uint32_t`:

```text
bits  0..7   local index 0
bits  8..15  local index 1
bits 16..23  local index 2
```

Это возможно, потому что meshlet содержит максимум 64 вершины, а локальный индекс находится в диапазоне 0..63.

## Разбиение на meshlets

Функция `MeshPipelineSystem::BuildMeshlets` проходит исходный index buffer по треугольникам. Для текущего блока ведутся:

- отображение глобального индекса в локальный;
- список уникальных глобальных индексов;
- список упакованных локальных треугольников.

Перед добавлением треугольника вычисляется, сколько новых уникальных вершин он потребует. Если новый треугольник превысит 64 вершины или 126 примитивов, текущий meshlet закрывается и начинается следующий. Meshlet также принудительно закрывается на границе каждого submesh Datsun, чтобы в одном блоке не смешивались материалы.

Псевдокод:

```text
for each source triangle
    count vertices absent in current meshlet

    if primitiveCount == 126 or vertexCount + newVertices > 64
        flush current meshlet

    convert three global indices to local indices
    pack local indices into uint32
    append primitive

flush last incomplete meshlet
```

Последний meshlet может содержать меньше 64 вершин и 126 треугольников. Его реальные размеры хранятся в `vertexCount` и `primitiveCount`, поэтому Mesh Shader не читает несуществующие элементы.

## Проверки корректности

После разбиения CPU проверяет:

- исходный index buffer состоит из троек;
- каждый глобальный индекс меньше числа вершин;
- каждый meshlet содержит 1..64 вершины;
- каждый meshlet содержит 1..126 треугольников;
- каждый локальный индекс меньше `meshlet.vertexCount`;
- сумма `primitiveCount` всех meshlets равна числу исходных треугольников.

При нарушении любого условия Mesh Pipeline не создаётся и возвращает понятное сообщение.

## Загрузка в GPU

Массивы сначала находятся в обычной CPU-памяти `std::vector`. Для каждого массива создаются:

- upload buffer в `D3D12_HEAP_TYPE_UPLOAD`;
- рабочий buffer в `D3D12_HEAP_TYPE_DEFAULT`.

CPU копирует данные в upload buffer через `Map`, затем command list вызывает `CopyBufferRegion`. После копирования default buffer переводится из `COPY_DEST` в `NON_PIXEL_SHADER_RESOURCE`, потому что его читает Mesh Shader.

Upload buffers сохраняются до завершения инициализационного command list и затем освобождаются функцией `ReleaseUploadResources`.

Для каждого рабочего буфера создаётся structured SRV. В descriptor heap используются четыре последовательных слота начиная с 448.

## Проверка поддержки Mesh Shader

Через `CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7)` читается:

```cpp
options.MeshShaderTier
```

Требуется значение, отличное от `D3D12_MESH_SHADER_TIER_NOT_SUPPORTED`. Для вызова `DispatchMesh` основной command list дополнительно запрашивается как `ID3D12GraphicsCommandList6`.

Если GPU или драйвер не поддерживает Mesh Shader, Sponza и остальная сцена продолжают работать, но Datsun не рисуется: для него специально не предусмотрен fallback через Vertex Pipeline.

## Root Signature

Mesh Pipeline root signature содержит три параметра:

```text
root 0  CBV b0       матрицы и диагностические параметры
root 1  SRV t0..t3   четыре буфера meshlet-геометрии
root 2  SRV t4..     таблица diffuse-текстур Datsun
```

Также создаётся статический linear wrap sampler `s0`.

Constant buffer имеет размер 512 байт и отдельную область для каждого buffered frame. В нём находятся:

- `World`;
- `ViewProjection` с TAA jitter;
- `PreviousWorld`;
- текущая и предыдущая стабильные view-projection matrices;
- базовый цвет;
- флаг диагностической окраски;
- индекс первого meshlet;
- число запускаемых meshlets.

## Создание Mesh Pipeline PSO

Mesh Shader нельзя поместить в старый `D3D12_GRAPHICS_PIPELINE_STATE_DESC`, рассчитанный на Vertex Shader. Используется pipeline state stream и `ID3D12Device2::CreatePipelineState`.

Stream содержит:

- root signature;
- Mesh Shader bytecode;
- Pixel Shader bytecode;
- blend state;
- rasterizer state;
- depth state;
- triangle topology;
- четыре формата G-buffer;
- `DXGI_FORMAT_D32_FLOAT` для depth;
- sample count 1.

DXC компилирует:

```text
MeshMain       ms_6_5
MeshPixelMain ps_6_0
```

## Работа Mesh Shader

Mesh Shader запускается группами по 128 потоков:

```hlsl
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
```

Одна thread group обрабатывает один meshlet:

```hlsl
meshletIndex = FirstMeshlet + groupId.x;
meshlet = Meshlets[meshletIndex];
```

Реальное количество выходов задаётся:

```hlsl
SetMeshOutputCounts(meshlet.vertexCount, meshlet.primitiveCount);
```

Потоки с номером меньше `vertexCount` создают выходные вершины. Они:

1. читают глобальный индекс из `UniqueVertexIndices`;
2. читают `SourceVertex`;
3. преобразуют позицию в world и clip space;
4. преобразуют нормаль;
5. передают UV;
6. вычисляют motion vector;
7. передают номер meshlet без интерполяции.

Потоки с номером меньше `primitiveCount` читают упакованный `uint32_t`, извлекают три локальных индекса и записывают `uint3` в массив выходных треугольников.

Условные проверки автоматически обрабатывают неполные meshlets.

## Запуск всей модели

В старом pipeline требовались `IASetVertexBuffers`, `IASetIndexBuffer` и `DrawIndexedInstanced`. Mesh Pipeline не использует Input Assembler.

Вместо этого вызывается:

```cpp
commandList->DispatchMesh(meshletCount, 1, 1);
```

Для Datsun число thread groups равно вычисленному числу meshlets. Каждая группа выдаёт свой участок вершин и треугольников в rasterizer.

В режиме одного meshlet `FirstMeshlet` равен выбранному индексу, а `DispatchMesh` запускает одну группу.

## Pixel Shader и G-buffer

Mesh Shader передаёт Pixel Shader те же данные, которые нужны существующему deferred renderer:

- clip-space position;
- world position;
- world normal;
- UV;
- motion vector.

Pixel Shader записывает четыре render targets:

```text
SV_Target0  albedo + metallic
SV_Target1  normal + roughness
SV_Target2  world position
SV_Target3  motion vector
```

Поэтому дальнейшие проходы не знают, была модель создана Vertex Shader или Mesh Shader. Deferred lighting, атмосфера, TAA и RT-тени продолжают работать через тот же G-buffer.

## Диагностическая окраска

Номер meshlet передаётся с модификатором `nointerpolation`. Pixel Shader хеширует индекс и получает стабильный псевдослучайный цвет.

При `DebugMeshlets == 0` Pixel Shader по `albedoSrvIndex` выбирает правильную diffuse-текстуру Datsun и умножает её на `Kd`. Поскольку соседние примитивы могут обращаться к разным дескрипторам, индекс оборачивается в `NonUniformResourceIndex`. При `DebugMeshlets != 0` используется диагностический цвет meshlet. Геометрия при этом не меняется — меняется только итоговый albedo.

Это позволяет проверить:

- границы блоков;
- отсутствие пропущенных треугольников;
- отсутствие разрывов;
- правильное соответствие meshlets исходной форме.

## Режим одного meshlet

Клавиша `N` переключает всю модель и один блок. Клавиши `,` и `.` меняют выбранный meshlet.

Этот режим нужен для проверки второго пункта задания: отдельный meshlet должен сохранять правильную форму, реагировать на камеру и использовать ту же world matrix, что исходная модель.

## LOD для Mesh Pipeline

Для Datsun создаются три независимых уровня детализации:

- `LOD0` — исходная OBJ-геометрия без упрощения;
- `LOD1` — vertex clustering по сетке 96 ячеек вдоль наибольшей стороны;
- `LOD2` — более грубый vertex clustering по сетке 48 ячеек.

При vertex clustering близкие вершины внутри одного material/submesh получают одного представителя. Треугольники, которые после объединения превратились в линию или точку, удаляются. Также удаляются повторяющиеся треугольники. Границы материалов сохраняются, поэтому разные части машины не смешивают текстуры.

Для каждого LOD отдельно выполняются:

1. построение meshlets;
2. создание vertex/meshlet/index GPU buffers;
3. проверка локальных индексов и ограничений 64/126;
4. выделение четырёх SRV в общей descriptor heap.

Текущий LOD выбирается по расстоянию от камеры до центра машины:

```text
LOD0 -> LOD1: дальше 18 м
LOD1 -> LOD0: ближе 14 м
LOD1 -> LOD2: дальше 48 м
LOD2 -> LOD1: ближе 42 м
```

Разные пороги включения и выключения образуют гистерезис. Благодаря ему LOD не переключается туда-обратно каждый кадр, когда камера находится точно на границе.

В заголовке окна отображаются активный `LOD0/LOD1/LOD2`, количество его вершин, треугольников и meshlets. Диагностические режимы `K`, `N`, `,` и `.` работают с текущим LOD.

## Порядок кадра

```text
shadow depth pass
        ↓
G-buffer render targets
        ↓
Sponza через Vertex Pipeline
        ↓
Cerberus через Vertex Pipeline
        ↓
Datsun через DispatchMesh в стандартной позиции
        ↓
корень через Vertex Pipeline
        ↓
кубы и terrain
        ↓
RT visibility
        ↓
deferred lighting
        ↓
atmosphere
        ↓
TAA
```

## Что показать на защите

1. Заголовок окна со статистикой Datsun.
2. Обычную текстурированную Datsun в стандартной позиции на сцене.
3. `K` — ту же модель, раскрашенную по meshlets.
4. `N` — один meshlet.
5. `,` и `.` — несколько соседних блоков.
6. Движение камеры: meshlet использует правильные camera/object matrices.
7. `BuildMeshlets` — глобальные и локальные индексы, ограничения 64/126 и проверки.
8. `MeshMain` — `SetMeshOutputCounts`, выходные вершины и `uint3` треугольники.
9. `Draw` — вызов `DispatchMesh` вместо `DrawIndexedInstanced`.

## Дополнительное задание

DirectStorage в исходном документе явно помечен как дополнительный пункт со звёздочкой. Обязательная ЛР5 реализована полностью без него. Текущая загрузка использует обычные upload/default D3D12 buffers и command list copy.
