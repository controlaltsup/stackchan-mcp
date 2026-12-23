Hand models for `hand_shape.py` (piedra, papel o tijera).

`hand_detector.tflite` and `hand_landmarks_detector.tflite` come unchanged from
Google MediaPipe's `hand_landmarker.task` (float16, version 1), Apache License 2.0:
https://storage.googleapis.com/mediapipe-models/hand_landmarker/hand_landmarker/float16/1/hand_landmarker.task

Sound model for `music_ear.py` (dancing when they hear music).

`yamnet.onnx` is Google MediaPipe's YAMNet audio classifier (float32, version 1),
Apache License 2.0, converted to ONNX with `tf2onnx --opset 17`, same results:
https://storage.googleapis.com/mediapipe-models/audio_classifier/yamnet/float32/1/yamnet.tflite
