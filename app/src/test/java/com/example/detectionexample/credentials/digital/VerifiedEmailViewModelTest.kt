package com.example.detectionexample.credentials.digital

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import com.example.detectionexample.util.MainDispatcherRule
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class VerifiedEmailViewModelTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private class FakeVerifiedEmailManager(
        context: Context,
        dataStore: DataStore<Preferences>,
    ) : VerifiedEmailManager(context, dataStore) {
        var nextResult: Result<VerifiedUserInfo> = Result.failure(IllegalStateException("unset"))

        override suspend fun requestVerifiedEmail(
            activityContext: Context,
            customNonce: String?,
        ): Result<VerifiedUserInfo> = nextResult
    }

    private lateinit var fakeManager: FakeVerifiedEmailManager
    private lateinit var mockContext: Context
    private lateinit var viewModel: VerifiedEmailViewModel

    @Before
    fun setUp() {
        mockContext = mockk(relaxed = true)
        fakeManager = FakeVerifiedEmailManager(mockContext, mockk(relaxed = true))
        viewModel = VerifiedEmailViewModel(fakeManager)
    }

    @Test
    fun initialState_isIdle() {
        val state = viewModel.uiState.value
        assertFalse(state.isLoading)
        assertNull(state.verifiedUser)
        assertNull(state.errorMessage)
        assertFalse(state.isPasskeyCreated)
    }

    @Test
    fun verifyEmail_whenSuccessful_updatesUiStateWithVerifiedUser() = runTest {
        val expectedUser = VerifiedUserInfo(
            email = "test.user@gmail.com",
            displayName = "Test User",
            isEmailVerified = true
        )
        fakeManager.nextResult = Result.success(expectedUser)

        viewModel.verifyEmail(mockContext)
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.isLoading)
        assertEquals(expectedUser, state.verifiedUser)
        assertNull(state.errorMessage)
    }

    @Test
    fun verifyEmail_whenFailure_updatesUiStateWithErrorMessage() = runTest {
        fakeManager.nextResult = Result.failure(RuntimeException("Verification dialog cancelled"))

        viewModel.verifyEmail(mockContext)
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.isLoading)
        assertNull(state.verifiedUser)
        assertEquals("Verification dialog cancelled", state.errorMessage)
    }

    @Test
    fun markPasskeyCreated_and_resetState_behaveCorrectly() {
        viewModel.markPasskeyCreated()
        assertTrue(viewModel.uiState.value.isPasskeyCreated)

        viewModel.resetState()
        val resetState = viewModel.uiState.value
        assertFalse(resetState.isPasskeyCreated)
        assertNull(resetState.verifiedUser)
    }
}
