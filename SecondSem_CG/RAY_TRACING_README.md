# Лабораторная работа 4 Мягкие RT тени

## Что реализовано

Работа использует DirectX Raytracing Pipeline и строит маску видимости направленного источника света. Маска вычисляется из мировых позиций и нормалей G-buffer, применяется только к прямому освещению и затем проходит через существующий TAA.

Поддерживаются три режима:

- `F1` — без теней;
- `F2` — жёсткая RT-тень, один луч в центр источника;
- `F3` — мягкая RT-тень, четыре случайных луча в угловой диск источника;
- `J` — показать маску видимости;
- `-` и `+` — уменьшить или увеличить угловой радиус источника;
- `T` — включить или выключить TAA, чтобы сравнить шум до и после накопления.

В TLAS входят четыре экземпляра:

1. Sponza;
2. движущийся Cerberus;
3. модель корня дерева;
4. один BLAS, содержащий 1000 демонстрационных кубов.

Cerberus меняет трансформацию каждый кадр. TLAS обновляется через `PERFORM_UPDATE`, поэтому его RT-тень движется вместе с моделью. Геометрия вне пирамиды видимости растровой камеры не удаляется из TLAS и продолжает отбрасывать тень.

## Последовательность одного кадра

1. Растеризация записывает альбедо, мировую нормаль, мировую позицию и motion vector в G-buffer.
2. G-buffer переводится из `RENDER_TARGET` в объединённое состояние `PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE`.
3. CPU записывает актуальные матрицы экземпляров в upload buffer описаний TLAS.
4. GPU обновляет TLAS.
5. `DispatchRays` запускает один ray-generation shader на каждый пиксель.
6. Шейдер читает мировую позицию и нормаль, создаёт shadow ray и записывает видимость в R8-текстуру.
7. Текстура переводится из `UNORDERED_ACCESS` в `PIXEL_SHADER_RESOURCE`.
8. Deferred lighting умножает только прямой вклад солнца на RT-видимость.
9. Атмосфера обрабатывает HDR-результат.
10. TAA репроецирует историю по motion vectors и накапливает разные случайные выборки мягкой тени.

## Главные типы данных

### `RayTracingGeometryInput`

Обычная C++-структура, описывающая один треугольный меш для DXR.

- `D3D12_GPU_VIRTUAL_ADDRESS VertexBuffer` — 64-битный GPU-адрес начала vertex buffer;
- `UINT VertexCount` — число вершин;
- `UINT VertexStride` — размер одной вершины в байтах;
- `D3D12_GPU_VIRTUAL_ADDRESS IndexBuffer` — GPU-адрес index buffer;
- `UINT IndexCount` — число индексов;
- `DXGI_FORMAT IndexFormat` — `R16_UINT` или `R32_UINT`;
- `XMFLOAT4X4 LocalToWorld` — преобразование локальных координат меша в мировые.

DXR читает только первые три `float` каждой вершины, потому что `VertexFormat` задан как `DXGI_FORMAT_R32G32B32_FLOAT`. Остальные поля `MeshVertex` пропускаются через `VertexStride`.

### `ComPtr<ID3D12Resource>`

`ID3D12Resource` представляет GPU-ресурс: буфер, текстуру или acceleration structure. `ComPtr` автоматически управляет COM-счётчиком ссылок и вызывает `Release`, когда объект больше не нужен.

### `D3D12_RAYTRACING_GEOMETRY_DESC`

Сообщает драйверу, где находятся вершины и индексы одного набора треугольников. Флаг `D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE` говорит, что any-hit shader не нужен: все поверхности непрозрачные.

### `D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS`

Описывает, что строит GPU:

- `BOTTOM_LEVEL` — BLAS из треугольников;
- `TOP_LEVEL` — TLAS из экземпляров BLAS;
- `PREFER_FAST_TRACE` — более дорогая сборка ради быстрых лучей;
- `ALLOW_UPDATE` — TLAS можно обновлять без полного перераспределения;
- `PERFORM_UPDATE` — текущая операция является обновлением.

### `D3D12_RAYTRACING_INSTANCE_DESC`

Ровно 64 байта с описанием одного экземпляра в TLAS:

- матрица `Transform[3][4]`;
- пользовательский `InstanceID`;
- восьмибитная маска видимости;
- смещение в hit-group table;
- GPU-адрес BLAS.

Матрицы приложения используют row-vector соглашение DirectXMath. Перед копированием в DXR они транспонируются функцией `StoreDxrTransform`.

### Scratch buffer и result buffer

Acceleration structure не создаётся обычным копированием данных. GPU строит пространственный индекс и временно использует scratch buffer как рабочую память. Готовая структура находится в result buffer.

- BLAS scratch удаляются после завершения начальной команды построения;
- TLAS scratch остаётся, потому что TLAS обновляется каждый кадр;
- result buffers BLAS и TLAS живут всё время работы приложения.

## Функции `RayTracingSystem.cpp`

### `CreateBuffer`

Создаёт committed buffer через `ID3D12Device::CreateCommittedResource`.

Параметры:

- `size` — количество байтов;
- `heapType` — `DEFAULT` для GPU-памяти или `UPLOAD` для данных, записываемых CPU;
- `initialState` — начальное состояние ресурса;
- `flags` — для acceleration structures требуется `ALLOW_UNORDERED_ACCESS`.

Буфер имеет `D3D12_RESOURCE_DIMENSION_BUFFER`, высоту 1 и `ROW_MAJOR` layout.

### `CompileLibrary`

Загружает `RayTracing.hlsl` через DXC и компилирует его в библиотеку `lib_6_3`. В отличие от обычного vertex/pixel pipeline, DXR state object получает не одну entry point, а библиотеку с экспортами `RayGeneration`, `Miss` и `ClosestHit`.

### `CreatePipeline`

Создаёт global root signature и `ID3D12StateObject`.

Root signature содержит:

- параметр 0 — TLAS SRV `t0`;
- параметр 1 — G-buffer position SRV `t1`;
- параметр 2 — G-buffer normal SRV `t2`;
- параметр 3 — visibility UAV `u0`;
- параметр 4 — 12 корневых 32-битных констант `b0`.

State object объединяет DXIL library, hit group, shader config, root signature и максимальную глубину рекурсии 1. Hit group `OpaqueHitGroup` ссылается на `ClosestHit`.

Payload содержит один `float visibility`, поэтому `MaxPayloadSizeInBytes` равен 4. Стандартные barycentric attributes занимают максимально допустимые 8 байт.

### `BuildAccelerationStructures`

Для каждого `RayTracingGeometryInput` функция:

1. создаёт `D3D12_RAYTRACING_GEOMETRY_DESC`;
2. запрашивает размеры через `GetRaytracingAccelerationStructurePrebuildInfo`;
3. выделяет scratch и result buffer;
4. записывает `BuildRaytracingAccelerationStructure`;
5. ставит UAV barrier.

После BLAS создаётся upload buffer для двух кадров описаний экземпляров. Двойная буферизация предотвращает перезапись CPU тех данных, которые GPU ещё может читать.

TLAS создаётся с `ALLOW_UPDATE`. Его scratch выбирается по максимуму между размером полной сборки и размером update scratch.

### `WriteInstanceDescriptions`

Заполняет текущую половину instance upload buffer. Каждый экземпляр получает новую world matrix и GPU-адрес соответствующего BLAS. Видимость установлена в `0xff`, поэтому shadow rays с маской `0xff` видят все экземпляры.

### `UpdateTopLevelAccelerationStructure`

Запускает обновление TLAS на месте:

- `SourceAccelerationStructureData` и `DestAccelerationStructureData` указывают на один TLAS;
- флаг `PERFORM_UPDATE` использует существующую структуру;
- после команды ставится UAV barrier, чтобы последующий `DispatchRays` увидел обновлённые данные.

BLAS не перестраивается, потому что вершины моделей не меняются. Меняется только матрица экземпляра Cerberus.

### `CreateShaderTable`

Shader table хранит идентификаторы программ, которые GPU может вызвать во время трассировки. Идентификаторы получаются через `ID3D12StateObjectProperties::GetShaderIdentifier`.

Таблица содержит три записи:

- ray-generation shader;
- miss shader;
- hit group.

Размер записи выровнен по `D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT`, а начала секций — по `D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT`.

### `CreateDescriptorsAndOutput`

Создаёт `DXGI_FORMAT_R8_UNORM` texture 2D. Одного нормализованного канала достаточно для значения видимости от 0 до 1.

Для одной текстуры создаются два представления:

- UAV — запись из ray-generation shader;
- SRV — чтение из deferred pixel shader.

Также создаётся специальный SRV TLAS с `D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE`.

### `UpdateAndDispatch`

Главная функция кадра:

1. записывает трансформации;
2. обновляет TLAS;
3. переводит output из SRV в UAV;
4. привязывает descriptor heap и root signature;
5. передаёт направление света, режим, радиус, номер выборки, bias и число лучей;
6. заполняет `D3D12_DISPATCH_RAYS_DESC` адресами shader table;
7. вызывает `DispatchRays` на размер экрана;
8. ставит UAV barrier и переводит output обратно в SRV.

## Как работает `RayTracing.hlsl`

### Получение начала луча

Каждый вызов `RayGeneration` соответствует одному пикселю. `DispatchRaysIndex` возвращает координаты пикселя. Из `GPosition` читается мировая позиция, из `GNormal` — мировая нормаль.

Чтобы луч не встретил тот же треугольник из-за погрешности float, начало смещается:

```text
origin = position + normal * NormalBias + directionToLight * NormalBias * 0.25
```

Дополнительно `RayDesc.TMin` равен `0.001`.

### Жёсткая тень

В режиме `Hard` создаётся один луч точно по направлению к центру далёкого источника. Если луч встретил геометрию, `ClosestHit` записывает 0. Если не встретил, `Miss` оставляет 1.

### Мягкая тень

Направленный источник трактуется как далёкий диск с угловым радиусом. Для каждого луча генерируется случайная точка на диске:

```text
r = sqrt(randomX) * tan(angularRadius)
phi = 2 * pi * randomY
```

Корень делает распределение равномерным по площади. Вокруг центрального направления строятся tangent и bitangent, после чего точка диска превращается в новое направление луча.

Видимость равна доле лучей, достигших источника:

```text
visibility = число промахов / общее число лучей
```

Если затенитель близок к принимающей поверхности, направления ещё не успевают сильно разойтись и контактная тень остаётся резкой. С увеличением расстояния между затенителем и поверхностью часть лучей проходит мимо, поэтому полутень расширяется. Увеличение углового радиуса расширяет веер направлений и полутень. При радиусе, близком к нулю, результат приближается к жёсткой тени.

### Почему меняется случайный рисунок

Seed зависит от координаты пикселя, номера dispatch и номера луча. Каждый кадр получает новый набор направлений. Один кадр шумный, но TAA постепенно усредняет независимые выборки.

## Применение в deferred lighting

`RayTracedVisibility` привязана как `t5`. Для направленного света:

```text
radiance = color * intensity * attenuation * visibility
```

На видимость умножается только direct lighting. Ambient IBL вычисляется отдельно после цикла источников, поэтому тень не превращает поверхность в абсолютно чёрную. Это соответствует физическому смыслу: перекрытый прямой свет не отменяет свет от окружения.

Клавиша `J` заставляет lighting pass вернуть `visibility.xxx` и показывает маску напрямую: белое означает видимый источник, чёрное — полное перекрытие, серое — полутень.

## Уменьшение шума

Мягкая тень использует четыре луча на пиксель в кадр. Этого недостаточно для чистой картинки без накопления, поэтому используется TAA из второй лабораторной:

- motion vectors находят соответствующий пиксель предыдущего кадра;
- история репроецируется;
- 3x3 neighborhood clamp не позволяет истории переносить яркость через границы объектов;
- доверие к истории уменьшается при быстром движении и disocclusion;
- разные случайные RT-выборки усредняются во времени.

Для сравнения нужно нажать `T`: без TAA шум мягкой тени заметен, с TAA он стабилизируется. При движении Cerberus motion vectors и history rejection уменьшают шлейф.

## Что показать на защите

1. Нажать `J` и показать бинарную или полутоновую маску видимости.
2. Повернуть камеру так, чтобы затеняющий объект оказался вне кадра, но его тень осталась в кадре.
3. Показать, что тень вращающегося Cerberus обновляется.
4. Нажать `F1`, `F2`, `F3` и сравнить отсутствие, жёсткую и мягкую тень.
5. В режиме `F3` менять размер источника `-` и `+`.
6. Сравнить контактную тень и тень на удалённой поверхности.
7. Выключить и включить TAA клавишей `T`, показав сырой шум и накопленный результат.

## Ограничения

Лабораторная требует непрозрачную геометрию, поэтому alpha-test материалы Sponza считаются непрозрачными. Частицы и процедурный terrain не включены в TLAS: в RT-сцене находятся основные OBJ-модели и все демонстрационные кубы. Направленный свет не имеет конечного расстояния, поэтому `TMax` задан большим значением. Для point light следовало бы использовать `TMax = distanceToLight - epsilon`.
