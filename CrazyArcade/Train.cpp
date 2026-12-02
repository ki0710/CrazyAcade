#include"Train.h"
#include "BoardRender.h"
#include"ResourceManager.h"
#include "CityState.h"
#include "MovementRules.h"

void init_train(Train& train) {
	train.Pos.left = kCityTrainStartX;
	train.Pos.top = kCityTrainTop;
	train.Pos.right = train.Pos.left + kCityTrainWidth; // 기차 폭
	train.Pos.bottom = train.Pos.top + kCityTrainHeight; // 기차 높이

	train.collisionP1 = false;
	train.collisionP2 = false;
	train.speed = kCityTrainStepPixels; // 기차 속도
	train.spawnTime = 0; // 기차 생성 시간
	train.spawnInterval = 1000; // 기차 생성 간격 (10초)
	train.is_spawned = false; // 기차가 생성되었는지 여부
}
void ApplyOnlineTrain(Train& train, const CityState& city) {
    train.is_spawned = city.trainStep >= 1 && city.trainStep <= kCityTrainTravelSteps;
    if (train.is_spawned) {
        train.Pos.left = CityTrainLeft(city.trainStep);
        train.Pos.right = train.Pos.left + kCityTrainWidth;
    }
    for (int i = 0; i < kCityDropCount; ++i) {
        const auto& falling = city.fallingItems[i];
        train.item[i].is_active = falling.item != 0;
        train.item[i].type = falling.item;
        train.item[i].pos = {falling.x, falling.y};
    }
}

int move_train(Train& train) {
	if (train.is_spawned) {
		train.Pos.left += train.speed;
		train.Pos.right += train.speed;
		
		if (train.Pos.left > kCityTrainEndX) {

			train.Pos.left = kCityTrainStartX;
			train.Pos.right = train.Pos.left + kCityTrainWidth; // 기차 폭
			train.is_spawned = false; // 기차가 다시 생성되지 않도록 설정
			train.collisionP1 = false; // 충돌 상태 초기화
			train.collisionP2 = false; // 충돌 상태 초기화
		}
		if (train.Pos.left == kCityDropTrainX) {
			return 1;
		}
	}
	else {
		train.spawnTime += 5;
		if (train.spawnTime >= train.spawnInterval) {
			train.is_spawned = true;
			train.spawnTime = 0; // 리셋
			train.collisionP1 = false; // 충돌 상태 초기화
			train.collisionP2 = false; // 충돌 상태 초기화
		}
	}
	
	return 0;
}

void draw_train(HDC hdc, Train& train)
{
	if (train.is_spawned) {
		HBITMAP trainBitmap = ResourceManager::GetBitmap(BitmapID::CityTrain);
		if (!trainBitmap) return;
		HDC trainDC = CreateCompatibleDC(hdc);
		if (!trainDC) return;
		HBITMAP oldTrainBitmap = (HBITMAP)SelectObject(trainDC, trainBitmap);
		TransparentBlt(hdc, train.Pos.left, train.Pos.top,
			train.Pos.right - train.Pos.left, train.Pos.bottom - train.Pos.top,
			trainDC, 0, 0,
			kCityTrainWidth, kCityTrainHeight,
			RGB(255, 0, 255));
		SelectObject(trainDC, oldTrainBitmap);
		DeleteDC(trainDC);
	}
}


void make_item(Train& train, Board board[MAP_TILES][MAP_TILES])
{
    if (!train.is_spawned) return;

    std::vector<GridCell> empty;
    for (int y = 0; y < MAP_TILES; ++y)
        for (int x = 0; x < MAP_TILES; ++x)
            if (board[y][x].obstacle == 0 && board[y][x].item == 0)
                empty.push_back({x, y});

    for (auto& item : train.item) {
        item = {};
        if (empty.empty()) continue;
        const auto index = rand() % empty.size();
        const auto cell = empty[index];
        empty[index] = empty.back();
        empty.pop_back();
        item.on_board_pos = {cell.x, cell.y};
        item.pos = {kCityDropStartX, kCityDropStartY};
        item.type = rand() % kCityClockItem + 1;
        item.is_active = true;
    }
}

void move_item(Train& train, Board board[MAP_TILES][MAP_TILES])
{
	for (int i = 0; i < kCityDropCount; ++i) {
		if (train.item[i].is_active) {
            const auto cell = train.item[i].on_board_pos;
            if (!IsMapCell(cell.x, cell.y)) {
                train.item[i].is_active = false;
                continue;
            }
			POINT& cur = train.item[i].pos;
			POINT target = GetBoardScreenPosition(train.item[i].on_board_pos.x, train.item[i].on_board_pos.y);

			// 방향 벡터 계산
			int dx = target.x - cur.x;
			int dy = target.y - cur.y;

			
			float distance = sqrtf(dx * dx + dy * dy);

			if (distance < 10.0f) {
				board[train.item[i].on_board_pos.y][train.item[i].on_board_pos.x].item = train.item[i].type; // 아이템을 보드에 추가
				train.item[i].is_active = false; // 아이템 비활성화
			}
			else {
				// 방향 벡터 정규화 후 10픽셀 이동
				float nx = dx / distance;
				float ny = dy / distance;

				train.item[i].pos.x += (int)(nx * 10);
				train.item[i].pos.y += (int)(ny * 10);
			}
		}
	}
}

