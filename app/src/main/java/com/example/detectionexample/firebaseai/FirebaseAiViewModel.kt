package com.example.detectionexample.firebaseai

import android.graphics.Bitmap
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.example.detectionexample.genai.FaceAttributeAnalysis
import dagger.hilt.android.lifecycle.HiltViewModel
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import javax.inject.Inject

data class FirebaseAiChatMessage(
    val sender: String,
    val text: String,
)

data class FirebaseAiUiState(
    val isConfigured: Boolean = false,
    val selectedModel: String = FirebaseAiLogicManager.DEFAULT_MODEL,
    val availableModels: List<String> = FirebaseAiLogicManager.SUPPORTED_MODELS,
    val isBusy: Boolean = false,
    val streamingReply: String = "",
    val messages: List<FirebaseAiChatMessage> = emptyList(),
    val lastAnalysis: FaceAttributeAnalysis? = null,
    val errorMessage: String? = null,
)

@HiltViewModel
class FirebaseAiViewModel @Inject constructor(
    private val aiManager: FirebaseAiLogicManager,
) : ViewModel() {

    private val _uiState = MutableStateFlow(
        FirebaseAiUiState(
            isConfigured = aiManager.isConfigured(),
            selectedModel = aiManager.selectedModelName,
        )
    )
    val uiState: StateFlow<FirebaseAiUiState> = _uiState.asStateFlow()

    fun refreshStatus() {
        _uiState.update {
            it.copy(
                isConfigured = aiManager.isConfigured(),
                selectedModel = aiManager.selectedModelName,
            )
        }
    }

    fun selectModel(modelName: String) {
        aiManager.resetChat(modelName)
        _uiState.update {
            it.copy(
                selectedModel = aiManager.selectedModelName,
                messages = emptyList(),
                streamingReply = "",
                errorMessage = null,
            )
        }
    }

    fun sendMessage(prompt: String, image: Bitmap? = null) {
        val trimmed = prompt.trim()
        if (trimmed.isEmpty() || _uiState.value.isBusy) return

        if (!aiManager.isConfigured()) {
            _uiState.update {
                it.copy(
                    isConfigured = false,
                    errorMessage = FirebaseAiLogicManager.UNCONFIGURED_MESSAGE
                )
            }
            return
        }

        _uiState.update {
            it.copy(
                isConfigured = true,
                isBusy = true,
                streamingReply = "",
                errorMessage = null,
                messages = it.messages + FirebaseAiChatMessage(sender = "user", text = trimmed)
            )
        }

        viewModelScope.launch {
            val accumulated = StringBuilder()
            try {
                aiManager.streamChatMessage(trimmed, image).collect { chunk ->
                    accumulated.append(chunk)
                    _uiState.update { it.copy(streamingReply = accumulated.toString()) }
                }
                _uiState.update {
                    it.copy(
                        streamingReply = "",
                        messages = it.messages + FirebaseAiChatMessage(
                            sender = "model",
                            text = accumulated.toString()
                        )
                    )
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                _uiState.update {
                    it.copy(
                        streamingReply = "",
                        errorMessage = e.localizedMessage ?: "Firebase AI request failed."
                    )
                }
            } finally {
                _uiState.update { it.copy(isBusy = false) }
            }
        }
    }

    fun analyzeFace(bitmap: Bitmap) {
        if (_uiState.value.isBusy) return
        if (!aiManager.isConfigured()) {
            _uiState.update {
                it.copy(
                    isConfigured = false,
                    errorMessage = FirebaseAiLogicManager.UNCONFIGURED_MESSAGE
                )
            }
            return
        }

        _uiState.update { it.copy(isBusy = true, errorMessage = null, lastAnalysis = null) }
        viewModelScope.launch {
            val result = aiManager.analyzeFaceStructured(bitmap)
            result.onSuccess { analysis ->
                _uiState.update { it.copy(isBusy = false, lastAnalysis = analysis) }
            }.onFailure { error ->
                _uiState.update {
                    it.copy(
                        isBusy = false,
                        errorMessage = error.localizedMessage ?: "Structured face analysis failed."
                    )
                }
            }
        }
    }
}
