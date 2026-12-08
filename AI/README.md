# AI – Logistic Regression pipeline

ไพป์ไลน์เทรนโมเดล Scikit-learn `LogisticRegression` เพื่อจำแนกว่าค่าน้ำจากเซนเซอร์
(`ph`, `water_temp`, `turbidity`, `tds` จาก `readings/node1` ดู `dashboard/SCHEMA.md`)
**ปกติ (0)** หรือ **ผิดปกติ (1)**

```
SimpleImputer(median) -> AbsDeviation (|x - median|) -> StandardScaler -> LogisticRegression
```

`AbsDeviation` เพิ่มฟีเจอร์ระยะห่างจาก median ของชุดเทรน เพราะ pH และอุณหภูมิผิดปกติได้ทั้งตอนต่ำเกินและสูงเกิน
ซึ่งโมเดลเชิงเส้นเรียนจากค่าดิบไม่ได้ (บนข้อมูลจำลอง: ROC AUC 0.68 → 0.997) ปิดได้ด้วย `--no-deviation`

| ไฟล์ | หน้าที่ |
|---|---|
| `pipeline.py` | สร้าง `Pipeline`, transformer `AbsDeviation` และ grid ของ hyperparameter (`C`, `class_weight`) |
| `data.py` | โหลด CSV / Firebase RTDB JSON export / สร้างข้อมูลจำลอง, ติด label ตามช่วงปลอดภัย (`SAFE_RANGES`) ถ้าไม่มีคอลัมน์ label |
| `train.py` | แบ่ง train/test, GridSearchCV, รายงานผล, บันทึก `models/logreg.joblib` + `models/metrics.json` |
| `predict.py` | โหลดโมเดลแล้วทำนายทีละค่า หรือทั้งไฟล์ |

## ติดตั้ง

```powershell
cd AI
python -m venv .venv
.venv\Scripts\Activate.ps1
pip install -r requirements.txt
```

## เทรน

```powershell
python train.py                                  # ใช้ข้อมูลจำลอง (ลองไพป์ไลน์ก่อนมีข้อมูลจริง)
python train.py --data data/readings.csv         # CSV ที่มีคอลัมน์ label (0/1)
python train.py --data data/export.json          # JSON ที่ export จาก Firebase RTDB
python train.py --data data/readings.csv --no-search --C 0.5
```

ตัวเลือกอื่น: `--target`, `--features`, `--no-deviation`, `--test-size`, `--cv`, `--seed`, `--out` (ดู `python train.py -h`)

## ลงบอร์ด (E7: on-device AI)

```powershell
python train.py --data data/export.json --time-split   # เทรน
python export_model.py                                  # -> firmware/gateway-node/include/model.h
```

แล้ว build/flash gateway ใหม่ โมเดลรันบน ESP32 ทุก reading (`src/gateway/ai.cpp`) ตอนบูตจะ log
`AI : on-device model: self-test 6/6 passed, x us per prediction` (เทียบคำตอบกับ scikit-learn)
และเขียน `ai/status` ให้ dashboard เอง (ไม่ต้องรัน `live.py`)

## ทำนาย

```powershell
python predict.py --ph 7.1 --water_temp 27 --turbidity 12 --tds 300
python predict.py --data data/new_readings.csv --out predictions.csv
```

เซนเซอร์ที่ไม่ได้ส่งค่ามาจะถูกเติมด้วย median จากชุดเทรน

โฟลเดอร์ `data/` และ `models/` ไม่ถูก commit (อยู่ใน `.gitignore`)
